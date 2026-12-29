//@ runDefault("--useGC=0", "--useJIT=0")

function bytesAllocated(Collection, iterable) {
    let before = heapCapacity();
    // Enough that rounding to whole blocks, which can be 64 KB, stays well inside the tolerance.
    for (let i = 0; i < 12000; ++i)
        new Collection(iterable);
    return heapCapacity() - before;
}

// A clone allocates one table, of the size that adding the keys one by one ends with.
function shouldAllocateLikeClone(Collection, array, original) {
    let actual = bytesAllocated(Collection, array);
    let expected = bytesAllocated(Collection, original);
    if (!(Math.abs(actual / expected - 1) < 0.1))
        throw new Error(`new ${Collection.name}(${JSON.stringify(array)}) allocated ${actual} bytes, expected ${expected}`);
}

for (let keys of ["aa,bb,cc,dd".split(","), "aa,bb,cc,dd,aa".split(","), "aa,bb,cc,dd,ee".split(",")]) {
    let set = new Set;
    let map = new Map;
    for (let key of keys) {
        set.add(key);
        map.set(key, 0);
    }
    shouldAllocateLikeClone(Set, keys, set);
    shouldAllocateLikeClone(Map, keys.map(key => [key, 0]), map);
}
