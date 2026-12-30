//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// Each Object.assign() adds four keys in one step, although the structures in between have cached their keys too.
const sources = Array.from({ length: 4 }, (_, step) => Array.from({ length: 4 }, (_, i) => ({ [`key${step}_${i}`]: i })));
const create = () => ({ x: 0 });
const ways = {
    keys: object => Object.keys(object).length,
    ownKeys: object => Reflect.ownKeys(object).length,
    forIn: object => {
        let count = 0;
        for (const key in object)
            count++;
        return count;
    },
};

for (const [name, countKeys] of Object.entries(ways)) {
    const partial = sources.flat().map((_, i, all) => Object.assign(create(), ...all.slice(0, i + 1)));
    for (let i = 0; i < 3; i++)
        partial.forEach(object => countKeys(object));

    const shared = { object: create(), partial };
    const state = new Int32Array(new SharedArrayBuffer(8));
    const writer = new Thread(() => {
        while (!Atomics.load(state, 0)) {
            const object = create();
            Atomics.store(shared, "object", object);
            for (const [a, b, c, d] of sources)
                Object.assign(object, a, b, c, d);
            Atomics.add(state, 1, 1);
        }
    });
    try {
        for (let i = 0; i < testLoopCount || Atomics.load(state, 1) < 500; i++) {
            const count = countKeys(Atomics.load(shared, "object"));
            assert(count % 4 === 1, `${name} found ${count} keys`);
        }
    } finally {
        Atomics.store(state, 0, 1);
        writer.join();
    }
}
