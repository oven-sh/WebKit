//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");
load("./resources/optimized.js", "caller relative");

// Lookups beside a writer that grows, shrinks and rehashes the table.
for (const keyOf of [i => i, i => "key" + i, i => BigInt(i)]) {
    const map = new Map, set = new Set;
    for (let i = 0; i < 4; ++i) {
        map.set(keyOf(i), i);
        set.add(keyOf(i));
    }
    const read = i => {
        shouldBe(map.get(keyOf(i & 3)), i & 3);
        assert(set.has(keyOf(i & 3)));
        const value = map.get(keyOf(4 + i % 32));
        assert(value === undefined || value === 4 + i % 32);
        const size = map.size;
        assert(size >= 4 && size <= 36 && set.size <= 36);
        return currentTier() >= requiredTier;
    };
    raceOptimized(20000, read, read, i => {
        const n = 4 + i % 32;
        if (i & 32)
            assert(map.delete(keyOf(n)) && set.delete(keyOf(n)));
        else {
            map.set(keyOf(n), n);
            set.add(keyOf(n));
        }
        return currentTier() >= requiredTier;
    });
}

// The value of an entry that is deleted between finding it and reading it.
{
    const map = new Map;
    const read = () => {
        for (let i = 0; i < 20; ++i)
            assert(typeof map.get(1) !== "symbol");
        for (const value of map.values())
            shouldBe(value, 1);
        return currentTier() >= requiredTier;
    };
    raceOptimized(50000, read, read, () => {
        map.set(1, 1).delete(1);
        return currentTier() >= requiredTier;
    });
}

// No write is lost.
{
    const map = new Map, set = new Set;
    const write = (i, thread) => {
        const key = i * 4 + thread;
        map.set(key, i);
        set.add(key);
        if (i >= 50) {
            shouldBe(map.get(key - 200), i - 50);
            assert(map.delete(key - 200) && set.delete(key - 200));
        }
        return currentTier() >= requiredTier;
    };
    raceOptimized(10000, write, write, write);
    shouldBe(map.size, 150);
    shouldBe(set.size, 150);
}

// No older value comes after a newer one, and a loop sees a write.
{
    const key = { };
    const map = new Map([[key, 0]]), weak = new WeakMap([[key, 0]]), aliases = [map, weak];
    const read = () => {
        const first = map.get(key), second = aliases[0].get(key), third = map.get(key);
        assert(first <= second && second <= third);
        const fourth = weak.get(key), fifth = aliases[1].get(key), sixth = weak.get(key);
        assert(fourth <= fifth && fifth <= sixth);
        return currentTier() >= requiredTier;
    };
    raceOptimized(50000, read, read, i => {
        map.set(key, i);
        weak.set(key, i);
        return currentTier() >= requiredTier;
    });

    let stop = false;
    const writer = new Thread(() => {
        for (let i = 0; !stop; ++i) {
            map.set(key, i);
            weak.set(key, i);
        }
    });
    raceOptimized(50, () => {
        for (const old = map.get(key); map.get(key) === old;);
        for (const old = weak.get(key); weak.get(key) === old;);
        return currentTier() >= requiredTier;
    });
    stop = true;
    writer.join();
}

// A walk finds the entries that stay, once and in order.
{
    const map = new Map, set = new Set;
    for (let i = 0; i < 6; ++i) {
        map.set(i, -i).set(100 + i, -100 - i);
        set.add(i).add(100 + i);
    }
    const walk = () => {
        let count = 0;
        const see = (value, key) => {
            assert(value === key || value === -key);
            if (key < 100)
                shouldBe(key, count++ % 6);
        };
        for (const [key, value] of map)
            see(value, key);
        for (const key of map.keys())
            see(key, key);
        for (const key of set)
            see(key, key);
        for (const [key, value] of set.entries())
            see(value, key);
        map.forEach(see);
        set.forEach(see);
        for (const key of new Set)
            assert(false);
        shouldBe(count, 36);
        return currentTier() >= requiredTier;
    };
    raceOptimized(3000, walk, walk, i => {
        const key = 100 + i % 16;
        if (i & 16) {
            map.delete(key);
            set.delete(key);
        } else {
            map.set(key, -key);
            set.add(key);
        }
        return currentTier() >= requiredTier;
    });
}

// Threads that share an iterator get each entry once.
{
    const map = new Map(Array.from({ length: 200 }, (_, i) => [i, i]));
    const newRound = () => ({ iterator: map.values(), taken: new Int32Array(200) });
    let current = newRound();
    const take = () => {
        const { iterator, taken } = current;
        for (const value of iterator)
            shouldBe(Atomics.add(taken, value, 1), 0);
        if (current.iterator === iterator)
            current = newRound();
        return currentTier() >= requiredTier;
    };
    raceOptimized(500, take, take, take);
}

// Weak tables that optimized code has made, while they are rehashed.
{
    const keys = Array.from({ length: 64 }, (_, i) => i % 7 ? { } : Symbol());
    const make = () => ({ map: new WeakMap().set(keys[0], 0), set: new WeakSet().add(keys[0]) });
    let tables = make();
    const read = i => {
        const { map, set } = tables;
        shouldBe(map.get(keys[0]), 0);
        assert(set.has(keys[0]) && !map.has(keys) && !set.has(keys));
        const value = map.get(keys[i & 63]);
        assert(value === undefined || value === (i & 63));
        return currentTier() >= requiredTier;
    };
    raceOptimized(50000, read, read, i => {
        if (!(i & 63))
            tables = make();
        tables.map.set(keys[i & 63], i & 63);
        tables.set.add(keys[i & 63]);
        if (i & 1)
            assert(tables.map.delete(keys[i & 63]));
        return currentTier() >= requiredTier;
    });
}

// The end of a loop over objects is no exit.
{
    const set = new Set([{ a: 1 }, { a: 2 }]);
    runOptimized(() => {
        let sum = 0;
        for (const object of set)
            sum += object.a;
        assert(sum === 3);
        return currentTier() >= requiredTier;
    });
}

// One thread fills tables of its own. Others read them meanwhile, and now and then write.
{
    const box = { map: new Map, set: new Set }, keys = Array.from({ length: 200 }, (_, i) => i & 1 ? i : "key" + i);
    const fill = () => {
        const map = box.map = new Map, set = box.set = new Set;
        for (let i = 0; i < keys.length; ++i) {
            map.set(keys[i], { i });
            set.add(keys[i]);
            map.set(i & 1 ? i : "key" + i, { i });
        }
        assert(set.size === keys.length && keys.every((key, i) => map.get(key).i === i));
        return currentTier() >= requiredTier;
    };
    const read = (call, thread) => {
        const { map, set } = box;
        for (let i = 0; i < 20; ++i) {
            const size = set.size;
            assert(!size || set.has(keys[size - 1]));
            assert((map.get(keys[size])?.i ?? size) === size);
        }
        if (thread === 2 && !(call & 63))
            assert(map.set(box, call).get(box) === call && map.delete(box));
        return currentTier() >= requiredTier;
    };
    raceOptimized(2000, fill, read, read);
}
