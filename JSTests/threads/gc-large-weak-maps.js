//@ requireOptions("--useJSThreads=1", "--gcMaxHeapSize=1000000", "--scribbleFreeCells=1", "--verifyGC=1", "--verifySoloMarking=1")
load("./resources/harness.js", "caller relative");

// Each key of a chain is only reachable through the entry before it, which is in another table.
const maps = [new WeakMap, new Thread(() => new WeakMap).join(), new WeakMap];
const length = 9;

function makeChain(id) {
    const first = { };
    for (let i = 0, key = first; i < length; ++i)
        maps[i % maps.length].set(key, key = { id, i });
    return first;
}

function lastOfChain(key, id) {
    for (let i = 0; i < length; ++i) {
        key = maps[i % maps.length].get(key);
        shouldBe(key.id, id);
        shouldBe(key.i, i);
    }
    return key;
}

// The tables grow while they are collected, and most of their entries die. A value that leads to its own key does not keep it.
const kept = inParallel(4, () => Array.from({ length: 300 }, (_, id) => {
    for (let i = 0; i < 10; ++i) {
        const key = { };
        maps[i % maps.length].set(key, { key, garbage: new Date, padding: new Array(50).fill(i) });
    }
    return makeChain(id);
}));
const checkChains = () => kept.forEach(keys => keys.forEach(lastOfChain));

fullGC();
checkChains();
gc();
assert((memoryUsageStatistics().objectTypeCounts.Date ?? 0) < 100, "the values of dead keys are alive");

// An old key gets a young value.
inParallel(4, index => kept[index].forEach((key, id) => maps[1].set(key, { text: "young " + id })));
edenGC();
inParallel(4, index => kept[index].forEach((key, id) => {
    // These take the places of dead keys.
    assert(maps.every(map => !map.has({ })));
    shouldBe(maps[1].get(key).text, "young " + id);
}));

// The tables shrink until they are small ones.
for (const keys of kept)
    keys.length = 1;
for (let i = 0; i < 2; ++i) {
    fullGC();
    checkChains();
}
