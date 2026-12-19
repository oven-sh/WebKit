//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--jsThreadCarriers=2", "--jsThreadSpareCarriers=0")
load("./resources/harness.js", "caller relative");

const set = key => (Atomics.store(state, key, 1), Atomics.notify(state, key));
const pause = milliseconds => Atomics.wait(state, "never", 0, milliseconds);
const count = 16;
const state = { started: 0, claimed: 0, defers: 0, ended: 0, never: 0 };
const startAfter = (key, func) => new Thread(() => (Atomics.add(state, "started", 1), Atomics.wait(state, key, 0), func()));

const threads = [
    startAfter("claimed", () => $vm.withCollectionsDeferred(() => (set("defers"), $vm.withModuleClaim(state, () => { })))),
    ...Array.from({ length: count }, () => startAfter("defers", () => Atomics.add(state, "ended", 1))),
];
while (Atomics.load(state, "started") < threads.length)
    pause(1);

// Each join() wakes the waiter, whose neighbors the owner is waiting for.
$vm.withModuleClaim(state, () => {
    set("claimed");
    for (const end = preciseTime() + 10; Atomics.load(state, "ended") < count;) {
        assert(preciseTime() < end, "the waiter has kept its carrier");
        new Thread(pause, 1).join();
    }
});
threads.forEach(thread => thread.join());
