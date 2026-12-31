//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// Threads that share an iterator get each element once.
const length = 4000;
const numbers = Array.from({ length }, (_, i) => i);
const P = Array.prototype;

const consumers = [
    iterator => { const mine = []; for (const x of iterator) mine.push(x); return mine; },
    iterator => { const mine = []; for (let step; !(step = iterator.next()).done;) mine.push(step.value); return mine; },
    iterator => [...iterator],
    iterator => iterator.toArray(),
];

for (const iterated of [numbers, Int32Array.from(numbers), { ...numbers, length }]) {
    for (const open of [P.keys, P.values, P.entries]) {
        const iterator = open.call(iterated);
        const results = inParallel(consumers.length, t => consumers[t](iterator)).flat();
        shouldBe(results.length, length);
        Int32Array.from(results, x => open === P.entries ? x[1] : x).sort().forEach((n, i) => shouldBe(n, i));
        shouldBe(iterator.next().done, true);
    }
}

const { next } = [].values();
shouldBe(next.name, "next");
shouldBe(next.length, 0);
shouldThrow(() => next.call(new Set().values()), TypeError);
shouldThrow(() => new next, TypeError);

const detached = new Uint8Array(2);
const ofDetached = detached.values();
detached.buffer.transfer();
shouldThrow(() => ofDetached.next(), TypeError);
