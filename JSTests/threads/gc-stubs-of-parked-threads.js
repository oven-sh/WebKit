//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useFTLJIT=1", "--thresholdForJITAfterWarmUp=20", "--thresholdForOptimizeAfterWarmUp=60", "--thresholdForOptimizeAfterLongWarmUp=60", "--thresholdForFTLOptimizeAfterWarmUp=200", "--useConcurrentJIT=0", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0", "--useAccessInlining=0", "--repatchBufferingCountdown=0", "--fireNoThreadsWatchpointAtStart=1")
load("./resources/harness.js", "caller relative");

// A Thread waits in a getter that the stub of a property cache has called. Nothing but the return address on its stack keeps the stub, and an
// eden collection does not look at a stack again that has not changed.

for (let round = 0; round < 20; round++) {
    const read = eval(`(function read(o) { return o.x + ${round}; })`);
    noInline(read);
    const state = { waits: 0, isOver: 0 };
    const waiting = {
        get x() {
            Atomics.store(state, "waits", 1);
            Atomics.notify(state, "waits");
            Atomics.wait(state, "isOver", 0);
            return 1;
        }
    };
    const thread = new Thread(() => {
        for (let i = 0; i < 2000; i++)
            read({ x: 1 });
        return read(waiting);
    });
    while (!Atomics.load(state, "waits"))
        Atomics.wait(state, "waits", 0, 1);
    // Other shapes make the cache drop the stub.
    const compile = new Thread(() => {
        for (let i = 0; i < 4; i++) {
            edenGC();
            read({ x: 1, ["y" + i]: 1 });
        }
        for (let i = 0; i < 30; i++) {
            const other = eval(`(function (o) { return o.x + o.y + ${i}; })`);
            for (let j = 0; j < 100; j++)
                other({ x: j, y: i });
        }
    });
    compile.join();
    Atomics.store(state, "isOver", 1);
    Atomics.notify(state, "isOver");
    shouldBe(thread.join(), 1 + round);
}
