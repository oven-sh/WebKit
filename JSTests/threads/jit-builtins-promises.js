//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");
load("./resources/optimized.js", "caller relative");

// Each value of a shared generator goes to one thread.
{
    const generator = (function* () {
        for (let i = 0; ; ++i)
            yield i;
    })();
    const counts = [0, 0, 0];
    const step = (i, thread) => {
        const optimized = currentTier() >= requiredTier;
        try {
            generator.next();
            ++counts[thread];
        } catch (error) {
            assert(error instanceof TypeError);
        }
        return optimized;
    };
    raceOptimized(3000, step, step, step);
    shouldBe(generator.next().value, counts[0] + counts[1] + counts[2]);
}


asyncTest(async () => {
    // No reaction is lost, and each runs on the thread that has added it.
    const box = { current: Promise.withResolvers(), stop: false };
    const settler = new Thread(() => {
        while (!box.stop) {
            const { resolve } = box.current;
            box.current = Promise.withResolvers();
            resolve();
        }
    });
    const react = (state, promise) => {
        state.isDone ||= state.isLast(currentTier() >= requiredTier);
        return promise.then(() => shouldBe(Thread.current, state.thread));
    };
    noInline(react);
    const reactOften = async () => {
        const state = { thread: Thread.current, isDone: false, isLast: countRunsInTier(3000, react) };
        while (!state.isDone) {
            await Promise.all(Array.from({ length: 100 }, () => react(state, box.current.promise)));
            shouldBe(Thread.current, state.thread);
        }
    };
    await Promise.all([reactOften(), new Thread(reactOften).asyncJoin(), new Thread(reactOften).asyncJoin()]).finally(() => box.stop = true);
    await settler.asyncJoin();

    // Loops on several threads over one async generator.
    const generator = (async function* () {
        for (let i = 0; Atomics.load(box, "unfinished"); ++i)
            yield box.last = i;
    })();
    box.unfinished = 3;
    const consume = async () => {
        const thread = Thread.current;
        const isLast = countRunsInTier(1000, consume);
        let count = 0, last = -1;
        for await (const value of generator) {
            assert(value > last && Thread.current === thread);
            last = value;
            ++count;
            if (isLast(currentTier() >= requiredTier))
                Atomics.sub(box, "unfinished", 1);
        }
        return count;
    };
    const counts = await Promise.all([consume(), new Thread(consume).asyncJoin(), new Thread(consume).asyncJoin()]);
    shouldBe(counts[0] + counts[1] + counts[2], box.last + 1);
});
