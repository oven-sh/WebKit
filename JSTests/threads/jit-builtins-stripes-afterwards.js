//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--contendedWritesToStripeMap=1", "--pauseFactorAfterSettlingMap=0")
load("./resources/harness.js", "caller relative");
load("./resources/optimized.js", "caller relative");

const canStripe = !!(jscOptions().useJSThreadsJIT && jscOptions().useJIT);
const striped = table => (table.delete(-1), table);
const isStriped = table => $vm.isUsedWithoutLock(table) === "striped";

// The size agrees with lookups, and leaves a table striped. The readers pause now and then, so that the writer stops keeping it.
{
    const set = striped(new Set([-2])), count = testLoopCount;
    for (const adds of [true, false]) {
        inParallel(3, reads => {
            for (let key = 0; !reads && key < count; ++key)
                adds ? set.add(key) : set.delete(key);
            const numberDone = () => adds ? set.size - 1 : count + 1 - set.size;
            for (let i = 0, done = 0; reads && done < count; ++i) {
                done = numberDone();
                assert(!done || set.has(done - 1) === adds);
                assert(done === count || set.has(done) !== adds || numberDone() > done);
                while (i % 500 === 499 && set.has(Math.min(done + 2000, count - 1)) !== adds) { }
            }
        });
    }
    striped(set);
    raceOptimized(200, () => (shouldBe(set.size, 1), currentTier() >= requiredTier));
    shouldBe(isStriped(set), canStripe);
}

// Copies are small.
{
    const set = striped(new Set([1, "b", 3n])), map = striped(new Map([["a", 1]]));
    const before = (fullGC(), gcHeapSize());
    const copies = Array.from({ length: 1000 }, () => [new Set(set), new Map(map)]);
    assert((fullGC(), gcHeapSize()) - before < 4e6, "they are large");
    const [copyOfSet, copyOfMap] = copies[999];
    for (let i = 2; i < 100; ++i)
        copyOfMap.set(i, copyOfSet.add(i).size);
    shouldBe([copyOfSet.has("b"), copyOfSet.has(3n), copyOfMap.get("a"), copyOfMap.get(99), set.size].join(), "true,true,1,101,3");
}

// A table that is only read from now on is settled.
if (canStripe) {
    const map = striped(new Map([[1, 2]]));
    for (const writes of [true, false]) {
        for (let round = 0; round < 50; ++round) {
            for (let i = 0; i < 10000; ++i)
                shouldBe(map.get(i), i === 1 ? 2 : undefined);
            if (writes)
                map.delete(0);
        }
        shouldBe(isStriped(map), writes);
    }
}
