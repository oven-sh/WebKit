//@ runDefault("--useDollarVM=1", "--numberOfGCMarkers=5", "--useConcurrentGC=0")

// A collection asks the pool of helper threads for a marking helper when one of its markers has cells to share
// (Collector::didShareCells), and not at its start. A helper that joins the collection of a small heap finds nothing to
// mark: it waits for the first cells, and at the end of the collection the conductor waits for it.
//
// Without concurrent GC: a collection that is not over at the end of its first pause gives its cells to a helper, which
// marks beside the mutator. On a slow machine that is also true of a small one.

const pool = () => $vm.helperThreadPoolStatistics();

// Next to nothing in the heap: no collection takes a task of the pool.
fullGC();
{
    const tasks = pool().GC.tasks;
    for (let collections = 0; collections < 100; collections++) {
        globalThis.young = { collections, a: [collections] };
        if (collections & 1)
            edenGC();
        else
            fullGC();
    }
    if (pool().GC.tasks !== tasks)
        throw new Error("collections of a small heap took " + (pool().GC.tasks - tasks) + " tasks of the pool. The pool: " + JSON.stringify(pool().GC));
    if (pool().GC.demand)
        throw new Error("a collection that is over asks the pool for " + pool().GC.demand + " helpers");
}

// A wide heap: the array gives its elements to one mark stack, which is 390 segments to share. A helper that is asked for
// comes if the collection lasts until the pool has sent it, so this is tried more than once.
globalThis.live = Array.from({ length: 200000 }, (_, i) => ({ i, a: [i] }));
for (let collections = 1; ; collections++) {
    const tasks = pool().GC.tasks;
    fullGC();
    if (pool().GC.tasks !== tasks)
        break;
    if (collections >= 200)
        throw new Error("no helper came to " + collections + " collections of a wide heap. The pool: " + JSON.stringify(pool().GC));
}
if (pool().GC.demand)
    throw new Error("a collection that is over asks the pool for " + pool().GC.demand + " helpers");
