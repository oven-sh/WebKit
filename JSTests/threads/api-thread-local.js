//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

const local = new ThreadLocal, other = new ThreadLocal;

shouldBe(local.value, undefined);
for (const value of [null, -0, NaN, 1n, "s", Symbol(), {}, undefined]) {
    local.value = value;
    shouldBe(local.value, value);
    shouldBe(other.value, undefined);
}

// The second round runs on the native threads of the first.
local.value = "main";
for (let round = 0; round < 2; round++) {
    inParallel(4, index => {
        shouldBe(local.value, undefined);
        for (let i = 0; i < 2000; i++) {
            local.value = { index, i };
            if (i === 1000)
                fullGC();
            shouldBe(local.value.index, index);
            shouldBe(local.value.i, i);
        }
    });
}
shouldBe(local.value, "main");

asyncTest(async () => {
    // It lasts as long as the thread, not only as its function.
    shouldBe(await new Thread(async () => {
        local.value = "thread";
        await new Promise(resolve => setTimeout(resolve));
        return local.value;
    }).asyncJoin(), "thread");

    // A value goes with its thread, or with its ThreadLocal.
    const remember = local => new WeakRef(local.value = { local });
    const threads = [];
    const ofEndedThreads = Array.from({ length: 50 }, (_, i) => (threads[i] = new Thread(remember, local)).join());
    const ofDroppedLocals = Array.from({ length: 50 }, () => remember(new ThreadLocal));
    await new Promise(resolve => setTimeout(resolve));
    fullGC();
    for (const refs of [ofEndedThreads, ofDroppedLocals])
        assert(refs.filter(ref => ref.deref()).length < 10);
    shouldBe(threads.length, 50);
});
