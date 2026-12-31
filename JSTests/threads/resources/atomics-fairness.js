// A benchmark: each use of Atomics beside each other one, on one object. It needs four free cores.
//     jsc --useJSThreads=1 [options of a tier] atomics-fairness.js -- <kind of storage> [pattern of cells]
// For each cell it prints the calls per millisecond of the one thread, and of the slowest of the others. Compare medians of two builds.
const withProperties = (object, count) => {
    for (let i = 0; i < count; ++i)
        object["p" + i] = 0;
    return Object.assign(object, { x: 0, y: 0 });
};
const kinds = {
    inline: [() => ({ x: 0, y: 0 }), "x", "y"],
    outOfLine: [() => withProperties({ }, 9), "x", "y"],
    dictionary: [() => (object => (delete object.p3, object))(withProperties({ }, 300)), "x", "y"],
    dense: [() => new Array(300).fill(0), 0, 1],
    shifted: [() => (array => (array.shift(), array))(new Array(300).fill(0)), 0, 1],
    sparse: [() => Object.assign([], { 1e7: 0, 2e7: 0 }), 1e7, 2e7],
};
const uses = {
    load: "Atomics.load(o, X)",
    add: "Atomics.add(o, X, 1)",
    store: "Atomics.store(o, X, n & 1023)",
    loop: "for (let v; v = Atomics.load(o, X), Atomics.compareExchange(o, X, v, v + 1) !== v && state[0] < 2;) { }",
    fail: "Atomics.compareExchange(o, X, -1, 0)",
    mutex: "while (Atomics.compareExchange(o, Y, 0, 1)) { } Atomics.store(o, Y, 0)",
    plain: "o[X] = n & 1023",
    holder: "o.length < 1e6 ? o.fill(1, 2) : Object.values(o)",
};

const [make, x, y] = kinds[arguments[0]];
const pattern = new RegExp(arguments[1] ?? "");

function measure(names) {
    const object = make(), state = new Int32Array(new SharedArrayBuffer(256));
    for (let i = 2; names.includes("holder") && i < (object.length < 1e6 ? 1e5 : 3000); ++i)
        object[i] = 0;
    const threads = names.map((name, index) => {
        const use = uses[name].replace(/\b[XY]\b/g, key => JSON.stringify(key === "X" ? x : y));
        const run = new Function("o", "state", "phase", "limit", `let n = 0; for (; state[0] === phase && n < limit; ++n) { ${use}; } return n; // ${names} ${index}`);
        return new Thread(() => {
            // A thread that starves would never get to its tier.
            for (let own = make(), end = preciseTime() + 0.04; preciseTime() < end;)
                run(own, state, 0, 200);
            Atomics.add(state, 1, 1);
            let calls = 0;
            for (let phase; (phase = Atomics.load(state, 0)) < 2;)
                calls += run(object, state, phase, 200) * phase;
            return calls;
        });
    });
    do
        sleepSeconds(0.02);
    while (Atomics.load(state, 1) < names.length);
    sleepSeconds(0.02);
    const start = preciseTime();
    Atomics.store(state, 0, 1);
    sleepSeconds(0.1);
    Atomics.store(state, 0, 2);
    const milliseconds = (preciseTime() - start) * 1000;
    const [one, ...others] = threads.map(thread => thread.join() / milliseconds);
    return [one, Math.min(...others)];
}

for (const one of Object.keys(uses)) {
    for (const other of Object.keys(uses)) {
        for (const count of [1, 3]) {
            const cell = `${one}/${count}${other}`;
            if ((count > 1 ? other !== "holder" : one <= other) && /Atomics/.test(uses[one] + uses[other]) && pattern.test(cell))
                print(cell, ...measure([one, ...Array(count).fill(other)]).map(rate => rate.toFixed(2)));
        }
    }
}
