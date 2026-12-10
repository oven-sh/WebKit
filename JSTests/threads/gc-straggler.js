//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--gcMaxHeapSize=1000000")
load("./resources/harness.js", "caller relative");

// A thread in native code that does not say so holds up collections. What it waits for has to happen all the same.
function startStraggler() {
    const state = new Int32Array(new SharedArrayBuffer(4));
    const thread = new Thread(() => {
        const held = { text: "held " + state.length };
        $vm.waitWithoutStopping(state);
        return held;
    });
    while (!Atomics.load(state, 0))
        sleepSeconds(0.001);
    return () => {
        Atomics.store(state, 0, 0);
        shouldBe(thread.join().text, "held 1");
    };
}

function allocate() {
    let last;
    for (let i = 0; i < 100000; ++i)
        last = { i, pair: [i, i] };
    return last.i;
}

{
    const release = startStraggler();
    allocate();
    shouldBe(inParallel(3, allocate).join(), "99999,99999,99999");
    release();
    gc();
}

{
    // The first to turn up cannot be kept waiting for the second, which waits for it to finish.
    const releaseFirst = startStraggler();
    const releaseSecond = startStraggler();
    const stopper = new Thread(() => $vm.withOtherThreadsStopped(() => 42));
    allocate();
    releaseFirst();
    allocate();
    releaseSecond();
    shouldBe(stopper.join(), 42);
    gc();
}
