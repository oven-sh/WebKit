//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0")
load("./resources/harness.js", "caller relative");

const set = (state, key) => (Atomics.store(state, key, 1), Atomics.notify(state, key));
const wait = (state, key) => Atomics.wait(state, key, 0);

// The targets stand for what only a narrow reference holds.
function deferAround(pause) {
    const targets = Array.from({ length: 50 }, () => ({ }));
    const references = new Thread(() => targets.map(target => new WeakRef(target))).join();
    $vm.withCollectionsDeferred(() => {
        targets.fill(null);
        pause();
        shouldBe(references.filter(reference => reference.deref()).length, 50);
    });
}

// Each has another Thread of the carrier collect while one is set aside.
const waitForHolder = hold => collect => {
    const state = { held: 0, deferred: 0, lock: new Lock };
    const holder = new Thread(() => hold(state, () => (set(state, "held"), wait(state, "deferred"), collect())));
    wait(state, "held");
    deferAround(() => (set(state, "deferred"), hold(state, () => { })));
    holder.join();
};
const pauses = [
    waitForHolder((state, run) => $vm.withModuleClaim(state, run)),
    waitForHolder((state, run) => state.lock.hold(run)),
    collect => deferAround(() => new Thread(collect).join()),
];
for (const pause of pauses) {
    for (const collect of [gc, fullGC, edenGC])
        new Thread(pause, collect).join();
}

// Snapshots wait for the deferral to end, and not for each other.
for (const takeSnapshot of [generateHeapSnapshot, generateHeapSnapshotForGCDebugging]) {
    const states = [1, 2].map(() => ({ deferred: 0, began: 0 }));
    const takers = states.map(state => new Thread(() => (wait(state, "deferred"), set(state, "began"), !!takeSnapshot())));
    new Thread(deferAround, () => states.forEach(state => (set(state, "deferred"), wait(state, "began")))).join();
    shouldBe(takers.every(taker => taker.join()), true);
}
