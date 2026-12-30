//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// Arrays of cached keys share their butterfly. A thread that holds the object's lock to store values must not make the list anew.
const butterflyOfKeys = object => describe(Object.keys(object)).match(/butterfly (0x[0-9a-f]+)/i)[1];
const create = () => JSON.parse(`{${Array.from({ length: 50 }, (_, i) => `"key${i}":${i}`)}}`);
const object = create(), values = create();
const state = new Int32Array(new SharedArrayBuffer(8));

const writer = new Thread(() => {
    while (!Atomics.load(state, 0)) {
        Object.assign(object, values);
        Atomics.add(state, 1, 1);
    }
});
try {
    while (!Atomics.load(state, 1)) { }
    for (let i = 0; i < 3; i++)
        Object.keys(object);
    const cached = butterflyOfKeys(object);
    for (let i = 0, lastRound = Atomics.load(state, 1) + 200; i < testLoopCount || Atomics.load(state, 1) < lastRound; i++)
        assert(butterflyOfKeys(object) === cached, `listing ${i} was not cached`);
} finally {
    Atomics.store(state, 0, 1);
    writer.join();
}
