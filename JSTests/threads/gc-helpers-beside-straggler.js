//@ $skipModes.merge([:small_heap, :collect_continuously]) # They start collections of their own, whose helpers would be counted too.
//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--helperThreadPoolTargetCapacity=4", "--numberOfGCMarkers=5", "--gcHelpersLeaveDelayMS=0")
load("./resources/harness.js", "caller relative");

// marking-helper-comes-back-to-its-collection.js, with threads: the helpers leave while the collector waits for a straggler. A collection
// asks for its helpers once, so it takes more tasks of the pool than it has helpers only if one came back.
const helpers = 4;
const tasks = () => $vm.helperThreadPoolStatistics().GC.tasks;
shouldBe($vm.helperThreadPoolStatistics().capacity, helpers);

globalThis.live = Array.from({ length: 200000 }, (_, i) => ({ i, a: [i] }));
// The allocations above may have started one that still has helpers.
fullGC();
const words = new Int32Array(new SharedArrayBuffer(4)), isOver = new Int32Array(new SharedArrayBuffer(4));
const straggler = new Thread(() => {
    while (!Atomics.load(isOver, 0))
        $vm.waitWithoutStopping(words);
});
const releaser = new Thread(() => {
    while (Atomics.load(isOver, 0) < 2) {
        sleepSeconds(0.01);
        Atomics.store(words, 0, 0);
    }
});
let collections = 0, most = 0;
for (const deadline = preciseTime() + 60; most <= helpers && preciseTime() < deadline; ++collections) {
    const before = tasks();
    fullGC();
    most = Math.max(most, tasks() - before);
}
Atomics.store(isOver, 0, 1);
straggler.join();
Atomics.store(isOver, 0, 2);
releaser.join();
assert(most > helpers, `no helper came back to one of ${collections} collections, which took at most ${most} tasks`);
