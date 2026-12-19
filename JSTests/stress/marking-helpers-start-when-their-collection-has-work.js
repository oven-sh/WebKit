//@ runDefault("--useDollarVM=1", "--helperThreadPoolTargetCapacity=4", "--numberOfGCMarkers=5")
//@ runDefault("--useDollarVM=1", "--helperThreadPoolTargetCapacity=4", "--numberOfGCMarkers=5", "--minimumBytesMarkedBeforeGCHelpersStart=0")

// A collection asks the pool of helper threads for its marking helpers when its conductor has work for them
// (Collector::startsHelpersLazily): 1 MB marked, or 512 cells of the remembered set. A collection that ends below both
// takes no task of the pool. With --minimumBytesMarkedBeforeGCHelpersStart=0 every collection asks as it begins, as
// upstream has it.

const tasks = () => $vm.helperThreadPoolStatistics().GC.tasks;
const startsAtBegin = !jscOptions().minimumBytesMarkedBeforeGCHelpersStart;

function tasksOf(collect) {
    const before = tasks();
    collect();
    return tasks() - before;
}

function expectNoTask(what, collect) {
    const rounds = 50;
    let taken = 0;
    for (let round = 0; round < rounds; round++)
        taken += tasksOf(collect);
    if (startsAtBegin) {
        if (!taken)
            throw new Error(what + ": " + rounds + " collections that ask for their helpers as they begin took no task of the pool");
        return;
    }
    if (taken)
        throw new Error(what + ": " + rounds + " collections with no work for a helper took " + taken + " tasks of the pool");
}

function expectTasks(what, collect) {
    for (let round = 0; round < 5; round++) {
        if (!tasksOf(collect))
            throw new Error(what + ": collection " + round + " took no task of the pool");
    }
}

// The engine's own objects are less than the volume that starts the helpers.
fullGC();
expectNoTask("a full collection of a small heap", fullGC);

// An eden collection that marks one Map of 1024 entries: more than 512 cells from one visit, and 70 KB.
const keys = Array.from({ length: 1024 }, (_, i) => "key" + i);
expectNoTask("an eden collection of a Map", () => {
    const map = new Map();
    for (const key of keys)
        map.set(key, { value: key, bytes: key.length });
    edenGC();
    if (map.size !== keys.length)
        throw new Error("the Map lost entries");
});

// Stores into fewer old cells than start the helpers, with nothing new to mark behind them.
const old = Array.from({ length: 100000 }, (_, i) => ({ i, other: null }));
fullGC();
expectNoTask("an eden collection with a small remembered set", () => {
    for (let i = 0; i < 400; i++)
        old[i].other = old[i + 1];
    edenGC();
});

// Stores into many old cells: the visits mark nothing, and the remembered set alone is the work.
expectTasks("an eden collection with a large remembered set", () => {
    for (let i = 0; i < old.length - 1; i++)
        old[i].other = old[i + 1];
    edenGC();
});

// A wide heap: the drain of the conductor shares cells once it has marked the volume.
expectTasks("a full collection of a wide heap", fullGC);
old.length = 0;

// A chain: its drain has one cell at a time and cannot share. The helpers start where the pause ends.
let chain = null;
for (let i = 0; i < 400000; i++)
    chain = { next: chain, i };
expectTasks("a full collection of a chain", fullGC);
if (chain.i !== 399999)
    throw new Error("the chain lost its head");
