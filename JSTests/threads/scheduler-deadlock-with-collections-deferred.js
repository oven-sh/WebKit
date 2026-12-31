//@ slow!
//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0", "--jsThreadTimeSlice=50")
load("./resources/harness.js", "caller relative");

const set = (state, key) => (Atomics.store(state, key, 1), Atomics.notify(state, key));
const wait = (state, key) => Atomics.wait(state, key, 0);
const takeClaimWhileDeferring = key => $vm.withCollectionsDeferred(() => $vm.withModuleClaim(key, () => { }));
const joinAll = threads => threads.map(thread => thread.join());

// A deadlock with the owner is still found, and the waiter goes on.
{
    const state = { ready: 0, ended: 0 };
    const threads = [1, 2].map(() => new Thread(() => (wait(state, "ready"), takeClaimWhileDeferring(state), set(state, "ended"))));
    $vm.withModuleClaim(state, () => (set(state, "ready"), wait(state, "ended")));
    joinAll(threads);
}
