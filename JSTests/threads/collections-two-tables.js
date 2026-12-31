//@ slow!
//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/rounds.js", "caller relative");

// Each of two threads changes a table and then looks in the other's. At least one of them sees the change.
const turns = 50000, fewestTurns = 200, secondsForEach = 0.25;
const makeKeys = (Table, length) => Array.from({ length }, (_, i) => Table.name.startsWith("Weak") ? { } : i);

function test(Table, prepare, change, isChanged) {
    const keys = makeKeys(Table, turns);
    const tables = [null, null], arrivals = new Int32Array(new SharedArrayBuffer(4)), stop = 2 * turns + 2;
    const seen = inParallel(2, side => {
        const results = [], [mine, other] = [new Table, new Table];
        try {
            const setUp = optimized("mine, key", `${prepare}; return mine;`, (func, turn) => func(mine, keys[turn % 64]));
            // A tail call would give the change time to be seen.
            const race = optimized("mine, other, key, delay", `while (delay--) { } ${change}; const result = ${isChanged}; return result;`, (func, turn) => {
                setUp(turn % 2 ? mine : other, keys[turn % 64]);
                func(turn % 3 ? mine : other, other, keys[turn % 64], turn % 4);
            });
            // Two in turn, so that one is not prepared while the other thread still looks in it.
            tables[side] = [new Table, new Table];
            for (let turn = 0, deadline = Infinity; turn < turns; ++turn) {
                tables[side][turn % 2] = setUp(tables[side][turn % 2], keys[turn]);
                if (turn === fewestTurns)
                    deadline = preciseTime() + secondsForEach;
                const delay = Math.random() * 32 | 0;
                if (preciseTime() > deadline)
                    break;
                let count = Atomics.add(arrivals, 0, 1) + 1;
                for (let spins = 0; count < 2 * (turn + 1); count = Atomics.load(arrivals, 0)) {
                    if (++spins > 10000)
                        Atomics.wait(arrivals, 0, count, 0.1);
                }
                if (count >= stop)
                    break;
                results.push(race(tables[side][turn % 2], tables[1 - side][turn % 2], keys[turn], delay));
            }
        } finally {
            Atomics.add(arrivals, 0, stop);
        }
        return results;
    });
    assert(seen.every(results => results.length >= fewestTurns - 1), "too few turns");
    const misses = seen[0].filter((result, turn) => !result && seen[1][turn] === false).length;
    return misses ? [`${Table.name}, ${prepare}; ${change}: both missed in ${misses} of ${seen[0].length} turns`] : [];
}

// Stores to a large table miss the cache, which leaves the interpreter time to get ahead of them.
function testJoin(Table) {
    const keys = makeKeys(Table, 200000), deadline = preciseTime() + 4 * secondsForEach;
    for (let round = 0; round < 10 && preciseTime() < deadline; ++round) {
        const tables = [new Table, new Table], isMatched = new Uint8Array(keys.length);
        inParallel(2, side => {
            for (let i = 0, mine = tables[side], other = tables[1 - side]; i < keys.length; ++i) {
                const key = keys[i];
                mine.set(key, i);
                if (other.has(key))
                    isMatched[i] = 1;
            }
        });
        if (isMatched.includes(0))
            return [`A join of two ${Table.name}s has lost a match`];
    }
    return [];
}

const failures = [];
for (const Table of [Map, WeakMap]) {
    failures.push(
        ...testJoin(Table),
        ...test(Table, `mine = new ${Table.name}`, "mine.set(key, 1)", "other.has(key)"),
        ...test(Table, "", "mine.set(key, 1)", "other.has(key)"),
        ...test(Table, "mine.set(key, 0)", "mine.set(key, 1)", "other.get(key) === 1"),
        ...test(Table, "", "mine.getOrInsert(key, 1)", "other.has(key)"),
        ...test(Table, "mine.set(key, 0)", "mine.delete(key)", "!other.has(key)"));
}
for (const Table of [Set, WeakSet]) {
    failures.push(
        ...test(Table, `mine = new ${Table.name}`, "mine.add(key)", "other.has(key)"),
        ...test(Table, "", "mine.add(key)", "other.has(key)"),
        ...test(Table, "mine.add(key)", "mine.delete(key)", "!other.has(key)"));
}
failures.push(
    ...test(Map, "mine.set(key, 0)", "mine.clear()", "!other.has(key)"),
    ...test(Set, "mine.add(key)", "mine.clear()", "!other.has(key)"));
assert(!failures.length, failures.join("\n"));
