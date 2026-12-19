//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

const cells = new Int32Array(new SharedArrayBuffer(16));

function waitForWaiter(index) {
    while (!waiterListSize(cells, index))
        Atomics.wait(cells, 3, 0, 1);
}

// A thread that waits holds up neither a collection nor a detach.
const waiter = new Thread(() => {
    const onStack = { value: [42] };
    return Atomics.wait(cells, 0, 0) + onStack.value[0];
});
waitForWaiter(0);
fullGC();
new ArrayBuffer(8).transfer();
shouldBe(Atomics.notify(cells, 0), 1);
shouldBe(waiter.join(), "ok42");

inParallel(2, thread => {
    for (let turn = thread; turn < 200; turn += 2) {
        while (Atomics.load(cells, 1) !== turn)
            Atomics.wait(cells, 1, turn - 1);
        Atomics.store(cells, 1, turn + 1);
        Atomics.notify(cells, 1);
    }
});

// waitAsync keeps its thread alive, and settles there.
for (const [timeout, expected] of [[Infinity, "ok"], [1e7, "ok"], [1, "timed-out"]]) {
    let result, settledOn;
    const thread = new Thread(async () => {
        result = await Atomics.waitAsync(cells, 2, 0, timeout).value;
        settledOn = Thread.current;
    });
    if (expected === "ok") {
        waitForWaiter(2);
        fullGC();
        shouldBe(Atomics.notify(cells, 2), 1);
    }
    thread.join();
    shouldBe(result, expected);
    shouldBe(settledOn, thread);
}
shouldBe(new Thread(() => Atomics.waitAsync(cells, 2, 1).value).join(), "not-equal");
shouldBe(new Thread(() => Atomics.waitAsync(cells, 2, 0, 0).value).join(), "timed-out");

asyncTest(async () => {
    const { value } = Atomics.waitAsync(cells, 2, 0);
    shouldBe(await new Thread(() => Atomics.notify(cells, 2)).asyncJoin(), 1);
    shouldBe(await value, "ok");
    shouldBe(Thread.current.id, 0);
});
