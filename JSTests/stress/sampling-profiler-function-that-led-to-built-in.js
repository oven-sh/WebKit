//@ requireOptions("--useShadowRealm=1")
//@ defaultNoEagerRun
//@ runDefault("--useJIT=0")
//@ runDefault("--useAOT=1") if $aot
//@ runDefault("--collectExtraSamplingProfilerData=1")

// A tail call leaves only built-in functions on the stack. The function that the job was entered for comes with them, but not among them.
if (platformSupportsSamplingProfiler()) {
    load("./sampling-profiler/samplesWithoutFrames.js", "caller relative");

    const text = JSON.stringify(Array.from({ length: 200 }, (_, i) => ({ i })));
    const makeParser = () => new Function(`"use strict"; return function parses(text) { return JSON.parse(text); };`)();
    const parses = makeParser();
    function revives() {
        "use strict";
        return JSON.parse("1", function reviver() { sleepSeconds(0.001); });
    }
    function calls(text) { JSON.parse(text); }
    function fails() {
        "use strict";
        return text();
    }
    class Subclass extends Promise { }
    for (let i = 0; i < testLoopCount; i++)
        parses("1");

    const hasFrameOfCOnTop = jscOptions().collectExtraSamplingProfilerData;
    function releaseSamples() {
        const samples = releaseSamplingProfilerSamples();
        for (const { frames, ledHere } of samples.stackTraces) {
            if (hasFrameOfCOnTop)
                frames.shift();
            frames.push(`after ${ledHere}`);
        }
        return samples;
    }
    async function expect(stack, ledHere, step) {
        const expected = [...stack, `after ${ledHere}`];
        // A Proxy takes time before it knows what to call.
        const isRight = tally => tally?.withStack(...expected) > tally?.withTopFrame(stack[0]) * (ledHere ? 0.3 : 0.9);
        for (let tally, attempts = 0; !isRight(tally); attempts++) {
            assert(attempts < 10, `${expected}: ${tally}`);
            tally = await new Tally(releaseSamples).repeatAsyncUntil(tally => tally.withTopFrame(stack[0]) >= 20, async () => {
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
        const job = callback => () => Promise.resolve(text).then(callback);
        await expect(["parse"], "parses", job(parses));
        await expect(["parse", "(host)"], "parses", job(new Proxy(parses, { })));
        await expect(["(host)"], "fails", job(new Proxy(fails, { })));
        await expect(["(host)"], "fails", job(new Proxy(class { }, { apply: fails })));
        await expect([""], "fails", () => Subclass.resolve().finally(fails));
        await expect(["parse", "wrapped"], "wrapped", job(new ShadowRealm().evaluate(`"use strict"; (function wrapped(text) { return JSON.parse(text); })`)));

        await expect(["parse"], undefined, job(JSON.parse));
        await expect(["parse", "calls"], undefined, job(calls));
        await expect(["sleepSeconds", "reviver", "parse"], undefined, job(revives));
        await expect(["fails"], undefined, job(fails));

        for (let found = 0, collected = 0, round = 0; found < 5 || !collected; round++) {
            failIfOutOfTime(() => `${found} found, ${collected} collected`);
            const reference = new WeakRef(makeParser());
            if (round % 2)
                startSamplingProfiler();
            await job(reference.deref())();
            pauseSamplingProfiler();
            await job(parses)();
            releaseWeakRefs();
            fullGC();
            const isAlive = !!reference.deref();
            collected += !isAlive;
            const { stackTraces } = releaseSamplingProfilerSamples();
            if (!stackTraces.some(({ ledHere }) => ledHere) || stackTraces.some(({ frames }) => frames.includes("parses")))
                continue;
            assert(isAlive, "the samples have not kept it");
            found++;
        }
    });
}
