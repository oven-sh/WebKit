//@ runDefault("--useDollarVM=1", "--helperThreadPoolTargetCapacity=4", "--numberOfGCMarkers=5", "--gcHelpersLeaveDelayMS=0", "--gcHelpersJoinWhenWorkIsShared=0")

// A marking helper that gave its thread back comes back when its collection has work again (Collector::recallHelpers).
//
// With --gcHelpersJoinWhenWorkIsShared=0 a collection asks the pool of helper threads for all of its helpers, once. (By
// default it asks for as many as it has work for, and helpers that left come back in that number.) The task of a helper
// ends when the helper leaves or when the collection ends, and the first helper that leaves takes the demand away. So a
// collection whose helpers leave and do not come back takes at most as many tasks of the pool as it has helpers. With no delay before the leave, the helpers of
// a synchronous collection leave where its collector thread gives the conn to the thread that waits for the collection,
// and the next stop of that thread asks for them.

const pool = () => $vm.helperThreadPoolStatistics();
const helpers = 4;
if (pool().capacity !== helpers)
    throw new Error("the capacity of the pool: " + pool().capacity + ", expected " + helpers);

// Enough in the heap for a collection to last until helpers come.
globalThis.live = Array.from({ length: 200000 }, (_, i) => ({ i, a: [i] }));
fullGC();
for (let collections = 1; ; collections++) {
    const tasks = pool().GC.tasks;
    fullGC();
    if (pool().GC.tasks - tasks > helpers)
        break;
    if (collections >= 200)
        throw new Error("helpers that left came back to none of " + collections + " collections. The pool: " + JSON.stringify(pool().GC));
}
