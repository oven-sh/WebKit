//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/rounds.js", "caller relative");

// "Holds" in docs/ThreadsJIT.md. A hold that is not released makes this test hang.

const size = 3000;
const rounds = Math.max(30, testLoopCount / 200 | 0);

// Each way out of the loop. The second exit at a place has been compiled already.
const add = optimized("a, b, x", "for (let i = 0; i < a.length; ++i) { a[i] = i; if (b[i] < 0 || b[i] + x > 100) return; b[i] += x; }", (func, turn) => func(filled(20, 0), filled(20, 0).fill(-1, 10 + turn % 20), 1));
for (const fifth of [0, -1, 2 ** 31 - 1, 2 ** 31 - 1, 2 ** 31 - 1]) {
    const a = filled(size, 0), b = filled(size, 0);
    b[4] = fifth | 0;
    const step = new Int32Array(1);
    const other = new Thread(() => {
        while (!Atomics.load(step, 0)) { }
        a.push(b.push(0));
        Atomics.store(step, 0, 2);
    });
    add(a, b, 1);
    Atomics.store(step, 0, 1);
    while (Atomics.load(step, 0) !== 2) { }
    other.join();
}

// The array of a store changes from turn to turn, and to a shorter one.
const alternate = optimized("box, n", "for (let i = 0; i < n; ++i) { const { a, b } = box; a[i] = i; box.a = b; box.b = a; }", func => func({ a: filled(20, 0), b: filled(20, 0) }, 20));
const long = filled(20, 0), short = filled(2, 0);
alternate({ a: long, b: short }, 8);
shouldBe(String(short), "0,1,,3,,5,,7");

// Threads that hold two arrays in opposite orders, lock them and allocate, lose no store and do not wait for each other.
const count = optimized("a, b, from, box", `
    for (let i = from; i < ${size}; i += 2) {
        ++a[i];
        box.last = box.list[0];
        ++b[i];
        if (!(i & 510))
            box.made = [i];
    }`, (func, turn) => func(filled(size, 0), filled(size, 0), turn & 1, boxOf(filled(1, 0))));
function boxOf(list) { return { ...filled(0, 0), a: 0, b: 0, c: 0, d: 0, e: 0, f: 0, g: 0, list, last: 0, made: null }; }
race(rounds, () => ({ a: filled(size, 0), b: filled(size, 0), box: boxOf(filled(1, 0)) }),
    ({ a, b, box }, round) => {
        for (let turn = 0; turn < 20; ++turn) {
            count(b, a, 1, box);
            [a, b, box.list][turn % 3].push(...box.list.slice(0, 10));
        }
        if (!(round % 10))
            gc();
    },
    ({ a, b, box }) => count(a, b, 0, box),
    ({ a, b }, turns) => assert([a, b].every(array => array.slice(0, size).every((x, i) => x === (i & 1 ? 20 : turns)))));

// An old array that is held by its shared bit still needs the write barrier, also behind a write that is proven to exit.
function put(array, index, value) { array[index] = value; }
const copy = optimized("to, from, rare", `
    let index, zero = 0;
    if (zero)
        index = 1;
    if (rare === 3)
        put(to, index, from);
    for (let i = 0; i < from.length; ++i)
        to[i] = from[i];`, func => (put(filled(4, ""), 1, { }), func(filled(20, ""), filled(20, { }), 0)));
const old = filled(90000, "");
for (let round = 0; round < 10; ++round) {
    fullGC();
    copy(old, Array.from({ length: 1000 }, (_, index) => ({ index })), 0);
    edenGC();
    Array.from({ length: 5000 }, () => ({ index: -1 }));
    assert(old.slice(0, 1000).every((object, index) => object.index === index));
}

// A hole is only undefined while nothing else is behind it.
const get = optimized("a, i", "return a[i];", (func, turn) => func(Object.assign(filled(3, "x"), { length: 5 }), turn % 7));
race(rounds, () => filled(size, "x"), array => {
    for (let turn = 0; turn < 50; ++turn) {
        array.splice(1, 0, "x", "x");
        array.splice(1, 2);
    }
    Object.setPrototypeOf(array, ["x", "x", "x"]);
    delete array[2];
}, array => shouldBe(get(array, 2), "x"));
