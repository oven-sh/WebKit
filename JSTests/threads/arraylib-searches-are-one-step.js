//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// None of these has a fast path for searches.
const preparations = [
    array => {
        Object.defineProperty(array, 0, { writable: false });
        Object.defineProperty(array, 0, { writable: true });
    },
    array => ensureArrayStorage(array),
    array => Object.setPrototypeOf(array, Object.create(Array.prototype, { 100: { value: 0 } })),
];

for (const prepare of preparations) {
    for (const finds of [a => a.includes(1), a => a.indexOf(1) >= 0, a => a.lastIndexOf(1) >= 0]) {
        const array = [0, 0, 0, 1];
        prepare(array);
        const state = { isDone: 0 };
        inParallel(3, t => {
            try {
                for (let i = 0; !Atomics.load(state, "isDone"); ++i) {
                    if (t)
                        assert(finds(array), `${finds} after ${prepare}`);
                    else if (i === 10000)
                        return;
                    else
                        i & 1 ? array.shift() : array.unshift(0);
                }
            } finally {
                Atomics.store(state, "isDone", 1);
            }
        });
    }
}
