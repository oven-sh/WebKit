// Two or three threads each make a few random calls on the same two Maps, Sets, WeakMaps or WeakSets at the same moment.
// What they return, and what the tables hold afterwards, must be what some order of the calls gives.
//
// Run it with the loop at the top of compile-race-fuzzer.js and -e "seed = $seed; seconds = 3". It needs idle cores.
// With `programs = n` it prints a script of n programs instead, which can be compiled ahead of time.
//
// The last line counts the programs, and those that had more than one outcome.

let state = seed * 2654435761 >>> 0 || 1;
function random(limit) {
    state ^= state << 13;
    state ^= state >>> 17;
    state ^= state << 5;
    return (state >>> 0) % limit;
}
const pick = list => list[random(list.length)];
const some = (length, make) => Array.from({ length }, (_, i) => make(i));

// Each gives the table and the key of a call, and whether it may write.
const kinds = {
    crossed: (thread, step) => [(thread + step) % 2, 0, !step],
    oneKey: () => [0, 0, random(4)],
    oneTable: (thread, step) => [0, (thread + step) % 2, !step || !random(3)],
    mixed: () => [random(2), random(2), random(2)],
    // Maps and Sets that have no storage yet.
    neverFilled: (thread, step) => kinds.crossed(thread, step),
};
globalThis.kind ??= Object.keys(kinds)[seed % 5];

function makeProgram() {
    const threads = pick([2, 2, 2, 3]), types = some(2, () => pick(["Map", "Set", ...kind === "neverFilled" ? [] : ["WeakMap", "WeakMap", "WeakSet"]]));
    const keys = some(2, i => pick(["{ }", "Symbol()", ...types.some(type => /Weak/.test(type)) ? [] : [`${i}`, `${i}`, `"k${i}"`, `${i}.5`, `${i}n`]]));
    const insert = (type, key, value) => /Map/.test(type) ? `set(${key}, ${value})` : `add(${key})`;
    const makers = types.map(type => {
        if (kind === "neverFilled")
            return `() => new ${type}`;
        // Some are about to grow or shrink.
        const count = pick([0, 0, 0, 1, 2, 3, 4, 7, 8, 15, 16]), deleted = pick([0, 0, count >> 1, count]);
        return `() => { const t = new ${type}; for (let i = 0; i < ${count}; ++i) t.${insert(type, "fillers[i]", 0)};`
            + some(2, i => random(3) ? "" : ` t.${insert(type, `k${i}`, pick([2, 2, "undefined"]))};`).join("")
            + ` for (let i = 0; i < ${deleted}; ++i) t.delete(fillers[i]); return t; }`;
    });
    let values = 2;
    const calls = some(threads, thread => some(threads > 2 ? 2 : pick([2, 2, 3]), step => {
        const [table, index, writes] = kinds[kind](thread, step), type = types[table], key = `k${index}`, value = random(8) ? ++values : "undefined";
        const changes = [insert(type, key, value), insert(type, key, value), `delete(${key})`];
        if (/Map/.test(type))
            changes.push(`getOrInsert(${key}, ${value})`, `getOrInsert(${key}, ${value})`);
        if (!/Weak/.test(type))
            changes.push("clear()");
        const call = writes ? pick(changes) : `${/Map/.test(type) ? pick(["get", "has"]) : "has"}(${key})`;
        return /^(set|add|clear)/.test(call) ? `(t${table}.${call}, 0)` : `+(t${table}.${call} ?? 15)`;
    }));
    const contents = types.flatMap((type, table) => [
        ...some(2, i => `(t${table}.has(k${i}) ? ${/Map/.test(type) ? `t${table}.get(k${i}) ?? 15` : 1} : 0)`),
        /Weak/.test(type) ? `+t${table}.has(fillers[2])` : `t${table}.size`,
    ]);
    const owners = some(2, table => random(3) ? table : random(threads));
    return `{ const k0 = ${keys[0]}, k1 = ${keys[1]};
        check(${JSON.stringify([...makers, `keys ${keys}, owners ${owners}`, ...calls.map(list => list.join("; "))].join("\n"))}, [${makers}], [${owners}],
        [${calls.map(list => `[${list.map(call => `(t0, t1) => ${call}`)}]`)}],
        [${calls.map(list => `(t0, t1) => { const ${list.map((call, i) => `r${i} = ${call}`)}; return ${list.map((_, i) => `r${i} << ${4 * i}`).join(" | ")}; }`)}],
        (t0, t1) => ${contents.reduce((sum, term) => `(${sum}) * 32 + ${term}`)}); }`;
}

function check(description, makers, owners, calls, bodies, contentsOf) {
    const threads = bodies.length, allowed = new Set, seen = new Set;
    const describe = (results, t0, t1) => `${results.map(result => result.toString(16))} ${contentsOf(t0, t1).toString(32)}`;
    (function explore(order, left) {
        if (left.some(count => count))
            return left.forEach((count, thread) => count && explore([...order, thread], left.with(thread, count - 1)));
        const t0 = makers[0](), t1 = makers[1](), results = left.slice(), steps = left.slice();
        for (const thread of order)
            results[thread] |= calls[thread][steps[thread]](t0, t1) << 4 * steps[thread]++;
        allowed.add(describe(results, t0, t1));
    })([], calls.map(list => list.length));

    const batch = 1000, batches = globalThis.batches ?? 20, words = new Int32Array(new SharedArrayBuffer(256)), tables = [null, null], results = bodies.map(() => new Int32Array(batch));
    function run(thread) {
        let goal = 0, noise = thread + 1;
        function meet() {
            goal += threads;
            for (let count = Atomics.add(words, 32, 1) + 1, spins = 0; count < goal; count = Atomics.load(words, 32)) {
                if (++spins > 100000)
                    Atomics.wait(words, 32, count, 0.1);
            }
        }
        for (let round = 0; round < batches; ++round) {
            owners.forEach((owner, table) => owner === thread && (tables[table] = Array.from({ length: batch }, makers[table])));
            meet();
            const [first, second] = tables, body = bodies[thread], mine = results[thread];
            for (let i = 0; i < batch; ++i) {
                const t0 = first[i], t1 = second[i];
                noise = Math.imul(noise, 1103515245) + 12345 | 0;
                // Some lookups are only quick enough to pass a store if their table is in the cache.
                if (i & 1)
                    noise += t0.has(words) + t1.has(words);
                meet();
                for (let delay = noise >>> 24 + round % 6; delay--;)
                    Atomics.load(words, 0);
                mine[i] = body(t0, t1);
            }
            meet();
            for (let i = 0; !thread && i < batch; ++i)
                seen.add(describe(results.map(list => list[i]), first[i], second[i]));
        }
    }
    const others = bodies.slice(1).map((_, i) => new Thread(() => run(i + 1)));
    run(0);
    others.forEach(thread => thread.join());
    const wrong = [...seen].filter(outcome => !allowed.has(outcome));
    if (wrong.length)
        throw new Error(`No order gives this outcome\n${wrong.join(" | ")}\n${description}\nAllowed: ${[...allowed].join(" | ")}`);
    ++counts[0];
    counts[1] += seen.size > 1;
}

const prelude = "var fillers = Array.from({ length: 16 }, () => ({ })), counts = [0, 0];";
if (globalThis.programs)
    print([prelude, check, ...some(programs, makeProgram), 'console.log(`done ${counts.join(" ")}`);'].join("\n"));
else {
    print(`kind ${kind}`);
    (0, eval)(prelude);
    for (const end = preciseTime() + seconds; preciseTime() < end;)
        new Function(makeProgram())();
    print(`done ${counts.join(" ")}`);
}
