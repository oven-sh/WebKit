//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");

// Threads pass a few tokens around, each time in another way of waiting. A lost wake-up is a hang.
function startExchange(rounds) {
    const lock = new Lock, hasToken = new Condition;
    const state = { tokens: 2, taken: 0, inside: 0 };
    function change(amount) {
        shouldBe(++state.inside, 1);
        state.tokens += amount;
        assert(state.tokens >= 0 && state.tokens <= 2);
        // Long enough for the lock to be handed over.
        if (amount < 0 && !(++state.taken % 100))
            sleepSeconds(0.002);
        state.inside--;
    }
    const take = () => {
        while (!state.tokens)
            hasToken.wait(lock);
        change(-1);
    };
    const takeAsync = async () => {
        while (!state.tokens)
            await hasToken.asyncWait(lock);
        change(-1);
    };
    const give = () => {
        change(1);
        hasToken.notify();
    };
    const holds = [
        func => lock.hold(func),
        func => lock.asyncHold(func),
        async func => {
            const release = await lock.asyncHold();
            await func();
            release();
        },
    ];
    const steps = [...holds.map(hold => () => hold(take)), ...holds.slice(1).map(hold => () => hold(takeAsync))];

    const threads = Array.from({ length: 6 }, (_, index) => new Thread(async () => {
        const self = Thread.current;
        for (let i = index; i < index + rounds; i++) {
            await steps[i % steps.length]();
            await holds[i % holds.length](give);
            shouldBe(Thread.current, self);
        }
    }));
    return { state, threads };
}

asyncTest(async () => {
    const { state, threads } = startExchange(300);
    await Promise.all(threads.map(thread => thread.asyncJoin()));
    shouldBe(state.taken, 1800);
    shouldBe(state.tokens, 2);

    // Wherever it finds them, a termination ends them all.
    for (const taken of [0, 1, 20, 100]) {
        const { state, threads } = startExchange(Infinity);
        while (Atomics.load(state, "taken") < taken)
            sleepSeconds(0.0001);
        $vm.terminateThreads();
        for (const thread of threads)
            shouldBe(shouldThrow(() => thread.join(), Error).message, "Thread was terminated");
    }
});
