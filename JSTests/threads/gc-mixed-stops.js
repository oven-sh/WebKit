//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--gcMaxHeapSize=1000000", "--scribbleFreeCells=1")
load("./resources/harness.js", "caller relative");

// Every way in which a thread stops, or stops the others, while cells of every kind of space change hands.
const steps = Number(globalThis.arguments?.[0] ?? 1500);
const firstSeed = Number(globalThis.arguments?.[1] ?? 1);

const kinds = [
    [id => ({ id }), value => value.id],
    [id => ({ ["key" + id]: id }), value => Object.values(value)[0]],
    [id => new Array(2000).fill({ id }), value => value[1999].id],
    [id => "x".repeat(300) + id, value => Number(value.slice(300))],
    [id => new Function(`return ${id};`), value => value()],
    [id => () => id, value => value()],
    [id => new (class { id() { return id; } }), value => value.id()],
    [id => new Map([["id", [id]]]), value => value.get("id")[0]],
    [id => { const key = { }; return [key, new WeakMap([[key, [id]]])]; }, ([key, map]) => map.get(key)[0]],
    [id => { const target = [id]; return [target, new WeakRef(target)]; }, value => value[1].deref()[0]],
    [id => new Float64Array(4000).fill(id), value => value[3999]],
    [id => BigInt(id) << 200n, value => Number(value >> 200n)],
    [id => Symbol(id), value => Number(value.description)],
    [id => new Error(id), value => value.stack && Number(value.message)],
    [id => new RegExp(`^${id}$`), value => value.test(value.source.slice(1, -1)) && Number(value.source.slice(1, -1))],
];

const slots = Array.from({ length: 200 }, () => ({ entry: null }));

function work(seed, count, mayStartThreads) {
    const random = limit => (seed = Math.imul(seed, 1103515245) + 12345 >>> 0, (seed >>> 8) % limit);
    const stops = [
        edenGC,
        edenGC,
        fullGC,
        gc,
        memoryUsageStatistics,
        () => sleepSeconds(0.001),
        () => Atomics.wait({ value: 0 }, "value", 0, random(20) ? 1 : 70),
        () => $vm.withOtherThreadsStopped(() => new Array(5000).fill(0)),
        () => $vm.withOtherThreadsStopped(edenGC),
        () => new ArrayBuffer(64).transfer(),
        () => random(8) || generateHeapSnapshot(),
        () => mayStartThreads && new Thread(work, random(1e6), 50, false).join(),
    ];
    const held = new Array(8).fill(null);
    for (let i = 0; i < count; ++i) {
        const id = 1 + random(1e6);
        const kind = random(kinds.length);
        const taken = Atomics.exchange(slots[random(slots.length)], "entry", { id, kind, value: kinds[kind][0](id) });
        if (!random(50))
            stops[random(stops.length)]();
        const entry = held[i % held.length];
        held[i % held.length] = taken;
        if (entry)
            shouldBe(kinds[entry.kind][1](entry.value), entry.id);
    }
}

inParallel(4, index => work(firstSeed * 4 + index, steps, true));
