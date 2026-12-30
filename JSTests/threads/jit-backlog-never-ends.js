//@ slow!
//@ skip unless $jitTests and supportsJSThreads?
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--jsThreadCarriers=1", "--jsThreadTimeSlice=10000", "--jsThreadsAnswerRequests=0", "--jsThreadsKeptApart=512")
//@ runInner({ :kind => "default", :additionalEnv => ["WTF_numberOfProcessorCores=1"] }) # Or idle carriers take the free cores at once.
load("./resources/harness.js", "caller relative");

async function test(carriers)
{
    const functions = Array.from({ length: 200 }, (_, i) => new Function(`return ${i} // ${carriers}`));
    const warmUp = () => functions.forEach(func => func());
    warmUp();
    await new Thread(warmUp).asyncJoin();
    const state = { missing: 24 };
    const starts = await Promise.all(Array.from({ length: state.missing }, () => new Thread(() => {
        const start = preciseTime();
        warmUp();
        for (Atomics.sub(state, "missing", 1); Atomics.load(state, "missing");) { }
        return start;
    }).asyncJoin()));

    // Each earns half a second of credit. The first and the last few are no backlog.
    const times = starts.sort((a, b) => a - b).map(start => start - starts[0]).slice(4, -2);
    assert(times.some((time, index) => time - times[index - 1] > 0.4), `there is no backlog on ${carriers} carriers: ${times}`);
    assert(times.some((time, index) => time - times[index - 3] < 0.5), `they start one at a time on ${carriers} carriers: ${times}`);
}

asyncTest(async () => {
    await test("new");
    await test("used");
});
