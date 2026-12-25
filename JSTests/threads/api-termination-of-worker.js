//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// Terminating a VM ends all of its threads, whatever its main thread is doing, and none of another VM's.

function workerMain(endOfMain) {
    const never = { value: 0 }, lock = new Lock, started = { count: 0 };
    const threads = [
        () => { for (;;) new Array(10); },
        () => Atomics.wait(never, "value", 0),
        () => { Atomics.waitAsync(never, "value", 0, 1e9); },
        () => lock.hold(() => new Condition().wait(lock)),
        () => { for (;;) try { new Thread(() => { }).join(); } catch { } },
    ].map(body => new Thread(() => {
        Atomics.add(started, "count", 1);
        Atomics.notify(started, "count");
        body();
    }));
    for (let count; (count = Atomics.load(started, "count")) < threads.length;)
        Atomics.wait(started, "count", count);
    postMessage(Thread.current.id);
    endOfMain(threads);
}

asyncTest(async () => {
    const latch = new Latch;
    const bystander = new Thread(() => { latch.wait(); return "alive"; });

    // A Worker keeps the thread that made it alive until it has exited.
    for (const endOfMain of [() => { }, () => { for (;;) { } }, threads => threads[0].join(), threads => { threads[0].asyncJoin(); }]) {
        let id;
        await new Thread(() => {
            const worker = new Worker(`(${workerMain})(${endOfMain})`, { source: "string" });
            worker.onmessage = ({ data }) => {
                id = data;
                worker.terminate();
            };
        }).asyncJoin();
        shouldBe(id, 0);
    }

    latch.open();
    shouldBe(bystander.join(), "alive");
});
