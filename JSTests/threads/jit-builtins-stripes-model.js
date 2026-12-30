//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--contendedWritesToStripeMap=1", "--pauseFactorAfterSettlingMap=0")
load("./resources/harness.js", "caller relative");

// Three Threads change their own keys of one table and of a model, in code that is being compiled, while this thread keeps settling it.
// `seed` and `seconds` can be set with -e.
function randomFrom(state) {
    state = Math.imul(state, 2654435761) || 1;
    return limit => (state ^= state << 13, state ^= state >>> 17, state ^= state << 5, (state >>> 0) % limit);
}
const random = randomFrom(globalThis.seed ?? 1);
const objects = Array.from({ length: 12000 }, (_, id) => ({ id }));
const kindsOfKeys = [id => id, id => id + 0.5, id => "k" + id, id => "a key that is too long to stand beside its entry " + id, id => "\u4e16" + id, id => BigInt(id) << 70n, id => objects[id]];
const idOf = key => typeof key === "object" ? key.id : typeof key === "bigint" ? Number(key >> 70n) : parseInt(/\d+/.exec(key));
// Then compilers lock the tables.
Object.freeze(new Map);
Object.freeze(new Set);

const counts = { tables: 0, striped: 0, steps: 0 };
function race() {
    const isMap = random(2), table = isMap ? new Map : new Set, range = [4, 60, 4000][random(3)], kind = random(9);
    const keyOf = id => kindsOfKeys[kind < 7 ? kind : id % 7](id);
    // Insertions and deletions that have begun and ended, in that order.
    const state = new Int32Array(new SharedArrayBuffer(32)), [stop, started, countsChanges] = [4, 5, random(2)];
    const step = new Function("T", "keyOf", "state", `const table = T; /* ${++counts.tables} */ return (model, id, choice, time) => {
        const key = keyOf(id), index = id / 3 | 0, entry = model[index];
        shouldBe(table.has(key), !!entry);
        ${isMap ? "shouldBe(table.get(key)?.time, entry?.time);" : ""}
        const change = choice < 2 ? (entry ? 2 : -1) : choice < 5 && !entry ? 0 : -1;
        if (${countsChanges} && change >= 0)
            Atomics.add(state, change, 1);
        if (choice < 2) {
            shouldBe(table.delete(key), !!entry);
            model[index] = null;
        } else if (choice < 5) {
            model[index] = { id, born: entry?.born ?? time, time: choice === 2 && entry ? entry.time : time };
            ${isMap ? "choice === 2 ? table.getOrInsert(key, { time }) : table.set(key, { time })" : "table.add(key)"};
        }
        if (${countsChanges} && change >= 0)
            Atomics.add(state, change + 1, 1);
    }`)(table, keyOf, state);
    const threads = [0, 1, 2].map(thread => new Thread(random => {
        const model = new Array(range).fill(null);
        let time = 0;
        for (Atomics.add(state, started, 1); (time & 63) || !time || !Atomics.load(state, stop);)
            step(model, 3 * random(range) + thread, random(6), ++time);
        Atomics.add(counts, "steps", time);
        return model.filter(Boolean).sort((a, b) => a.born - b.born);
    }, randomFrom(random(1e9))));

    const sizes = [() => table.size, () => new table.constructor(table).size, () => (table.keys().next(), table.size), () => (table.more = 1, delete table.more, table.size), () => (edenGC(), table.size)];
    let wasStriped = false;
    try {
        for (const end = preciseTime() + 0.02 * (1 + random(6)), rarity = 1 << random(16); preciseTime() < end || Atomics.load(state, started) < 3;) {
            wasStriped ||= $vm.isStriped(table);
            const inserted = Atomics.load(state, 1), deleted = Atomics.load(state, 3);
            const size = sizes[random(rarity) ? 0 : random(sizes.length)]();
            assert(!countsChanges || (size >= inserted - Atomics.load(state, 2) && size <= Atomics.load(state, 0) - deleted), "the table never had that size");
            if (!random(64))
                sleepSeconds(0.0002);
        }
    } finally {
        Atomics.store(state, stop, 1);
    }
    counts.striped += wasStriped;

    const models = threads.map(thread => thread.join()), seen = [0, 0, 0];
    shouldBe(table.size, models.flat().length);
    table.forEach((value, key) => {
        const id = idOf(key), entry = models[id % 3][seen[id % 3]++];
        shouldBe(id, entry.id);
        assert(table.has(keyOf(id)) && (!isMap || value.time === entry.time));
    });
    shouldBe(seen.join(), models.map(model => model.length).join());
    shouldBe(table.size, models.flat().length);
}

for (const end = preciseTime() + (globalThis.seconds ?? 1); preciseTime() < end;)
    race();
if (globalThis.seed)
    print(`done: ${counts.tables} tables, ${counts.striped} striped, ${counts.steps} steps`);
