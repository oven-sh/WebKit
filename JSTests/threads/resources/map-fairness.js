// A benchmark like atomics-fairness.js: each use of one Map or Set beside each other one.
//     jsc --useJSThreads=1 [options of a tier] map-fairness.js -- <kind of table> [pattern of cells]
const kinds = {
    tiny: [Map, 8, i => i],
    numbers: [Map, 1024, i => i],
    large: [Map, 1 << 17, i => i],
    strings: [Map, 1024, i => "key" + i],
    objects: [Map, 1024, i => ({ i })],
    set: [Set, 1024, i => i],
};
const [Table, size, keyOf] = kinds[arguments[0]];
const pattern = new RegExp(arguments[1] ?? "");
const put = key => Table === Map ? `t.set(${key}, n)` : `t.add(${key})`;
const uses = {
    get: `sink ^= t.${Table === Map ? "get" : "has"}(key)`,
    overwrite: put("key"),
    churn: `${put("own")}; t.delete(own)`,
    mostlyGet: `if (n & 63) sink ^= t.has(key); else ${put("own")}, t.delete(own)`,
    size: "sink ^= t.size",
    oldest: `const first = t.keys().next().value; if (t.delete(first)) ${put("first")}`,
    iterate: "for (const each of t.keys()) ++sink",
    copy: "sink ^= new Table(t).size",
};
const keys = Array.from({ length: size + 4 * 64 }, (_, i) => keyOf(i));
const make = (length = size) => new Table(keys.slice(0, length).map(key => Table === Map ? [key, 0] : key));

function measure(names) {
    const table = make(), state = new Int32Array(new SharedArrayBuffer(256));
    const threads = names.map((name, index) => {
        const run = new Function("t", "state", "phase", "start", `let n = start, sink = 0;
            for (; state[0] === phase && n < start + 200; ++n) {
                const key = keys[Math.imul(n, 40503) & ${size - 1}], own = keys[${size + 64 * index} + (n % 61)];
                ${uses[name]};
            }
            return n - start + (sink === 123456789); // ${names}`);
        return new Thread(() => {
            // A thread that starves would never get to its tier.
            for (let end = preciseTime() + 0.05; preciseTime() < end;)
                run(make(8), state, 0, 0);
            Atomics.add(state, 1, 1);
            let calls = 0;
            for (let phase, start = 0; (phase = Atomics.load(state, 0)) < 2; start = start + 200 & 0xfffffff)
                calls += run(table, state, phase, start) * phase;
            return calls;
        });
    });
    do
        sleepSeconds(0.02);
    while (Atomics.load(state, 1) < names.length);
    sleepSeconds(0.03);
    const start = preciseTime();
    Atomics.store(state, 0, 1);
    sleepSeconds(0.15);
    Atomics.store(state, 0, 2);
    const milliseconds = (preciseTime() - start) * 1000;
    const [one, ...others] = threads.map(thread => thread.join() / milliseconds);
    return [one, Math.min(...others)];
}

for (const one of Object.keys(uses)) {
    for (const other of Object.keys(uses)) {
        for (const count of [1, 3]) {
            const cell = `${one}/${count}${other}`;
            // Without a writer nothing is striped.
            if ((count > 1 || one <= other) && /t\.(set|add)/.test(uses[one] + uses[other]) && pattern.test(cell))
                print(cell, ...measure([one, ...Array(count).fill(other)]).map(rate => rate.toFixed(3)));
        }
    }
}
