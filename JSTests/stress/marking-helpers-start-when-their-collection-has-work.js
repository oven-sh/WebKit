//@ runDefault("--useDollarVM=1", "--helperThreadPoolTargetCapacity=4", "--numberOfGCMarkers=5", "--maximumGCPauseBeforeHelpersStartMS=1000000")
//@ runDefault("--useDollarVM=1", "--helperThreadPoolTargetCapacity=4", "--numberOfGCMarkers=5", "--maximumGCPauseBeforeHelpersStartMS=1000000", "--useStochasticMutatorScheduler=0")
//@ runDefault("--useDollarVM=1", "--helperThreadPoolTargetCapacity=4", "--numberOfGCMarkers=5", "--minimumBytesMarkedBeforeGCHelpersStart=0")
//@ runDefault("--useDollarVM=1", "--helperThreadPoolTargetCapacity=4", "--numberOfGCMarkers=5", "--maximumGCPauseBeforeHelpersStartMS=0", "--minimumGCPauseMS=0", "--gcPauseScale=0")
//@ runDefault("--useDollarVM=1", "--helperThreadPoolTargetCapacity=4", "--numberOfGCMarkers=5", "--collectContinuously=1")

// A collection asks the pool of helper threads for its marking helpers when its conductor has had work for them
// (Collector::startsHelpersLazily): 1 MB of cells that it marked or visited again. A collection that ends below that asks
// for none. A collection also asks as it begins where the last collection of its scope had that work. The pool counts
// the requests of its clients, and a collection that the test asks for is through when the function returns, so nothing
// here waits for a thread.
//
// The first two runs have no limit on the time that a collection may take to show its work: a machine that gives this
// thread no processor must not start a helper. The others ask for the helpers of every collection: with
// --minimumBytesMarkedBeforeGCHelpersStart=0 and with --collectContinuously=1 as it begins, as upstream has it, and with
// --maximumGCPauseBeforeHelpersStartMS=0 at the end of its first pause, which these options make as short as it can be.

const requests = () => $vm.helperThreadPoolStatistics().GC.requests;
const options = jscOptions();
const everyCollectionAsks = !options.minimumBytesMarkedBeforeGCHelpersStart || !!options.collectContinuously || !options.maximumGCPauseBeforeHelpersStartMS;

function requestsOf(collect) {
    const before = requests();
    collect();
    return requests() - before;
}

// The collection before the first one was small, so the first one begins with no helper.
function expectNoRequest(what, collect) {
    for (let round = 0; round < 30; round++) {
        const asked = requestsOf(collect);
        if (!!asked !== everyCollectionAsks)
            throw new Error(what + ": collection " + round + " asked the pool " + asked + " times");
    }
}

// The collection before the first one was small, so the first one asks when it has had the work. The others ask as they
// begin.
function expectRequests(what, collect) {
    for (let round = 0; round < 3; round++) {
        if (!requestsOf(collect))
            throw new Error(what + ": collection " + round + " did not ask the pool for a helper");
    }
}

// The engine's own objects are less than the work that starts the helpers.
fullGC();
edenGC();
expectNoRequest("a full collection of a small heap", fullGC);

// One Map of 1024 entries: more than 512 cells from one visit, and 70 KB.
const keys = Array.from({ length: 1024 }, (_, i) => "key" + i);
expectNoRequest("an eden collection of a Map", () => {
    const map = new Map();
    for (const key of keys)
        map.set(key, { value: key, bytes: key.length });
    edenGC();
    if (map.size !== keys.length)
        throw new Error("the Map lost entries");
});

// Stores into 1000 small old cells: their visits mark nothing, and are 32 KB.
const few = Array.from({ length: 2000 }, (_, i) => ({ i, other: null }));
fullGC();
edenGC();
expectNoRequest("an eden collection with a small remembered set", () => {
    for (let i = 0; i < 1000; i++)
        few[i].other = few[i + 1];
    edenGC();
});

// A chain: its drain has one cell at a time and cannot share. The helpers start where the pause ends.
let chain = null;
for (let i = 0; i < 400000; i++)
    chain = { next: chain, i };
expectRequests("a full collection of a chain", fullGC);
if (chain.i !== 399999)
    throw new Error("the chain lost its head");
chain = null;
fullGC();

// A wide heap: the drain of the conductor shares cells once it has marked the volume.
const many = Array.from({ length: 100000 }, (_, i) => ({ i, other: null }));
expectRequests("a full collection of a wide heap", fullGC);

// Stores into 100,000 small old cells: their visits mark nothing, and are the work.
edenGC();
expectRequests("an eden collection with a large remembered set", () => {
    for (let i = 0; i < many.length - 1; i++)
        many[i].other = many[i + 1];
    edenGC();
});

// The last eden collection had the work, so the next one asks as it begins, and has none. The one after it does not ask.
if (!requestsOf(edenGC))
    throw new Error("the eden collection after one with work for the helpers did not ask the pool as it began");
expectNoRequest("an eden collection after one with no work", edenGC);
many.length = 0;

// One store into each of 64 old arrays of 100,000 elements: the second visit has scanned more than the volume, and the
// other arrays are for the helpers.
const element = { element: true };
const largeArrays = Array.from({ length: 64 }, () => new Array(100000).fill(element));
fullGC();
edenGC();
expectRequests("an eden collection that visits a few large arrays again", () => {
    for (const array of largeArrays)
        array[0] = keys;
    edenGC();
});
largeArrays.length = 0;
fullGC();
edenGC();

// A constraint walks every WeakMap in each collection: parallel work that marks nothing.
const weakMaps = Array.from({ length: 100000 }, () => new WeakMap());
fullGC();
expectRequests("an eden collection beside many WeakMaps", edenGC);
weakMaps.length = 0;
