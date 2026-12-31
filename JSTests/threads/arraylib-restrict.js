//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

const P = Array.prototype;
const rest = (...values) => values;
const names = Object.getOwnPropertyNames(P).filter(name => typeof P[name] === "function" && name !== "constructor");
const uses = [
    ...names.map(name => a => {
        const result = P[name].call(a, /sort/i.test(name) ? undefined : Object.assign(x => x, { toString: () => "1" }));
        return result?.next ? [...result] : result;
    }),
    a => [...a],
    a => Array.from(a),
    a => rest.apply(null, a),
    a => [1].concat(a),
    a => [1].concat([2], a),
    a => [[a]].flat(2),
    a => [a].join(),
    a => `${a}`,
    a => [...new Set(a)],
    ([x]) => x,
];

// The owner sees no difference, and every other thread is refused.
for (const make of [() => [], () => [3, 1, 2], () => [0.5, , 1.5], () => ["b", "a"]]) {
    const restricted = make();
    Thread.restrict(restricted);
    new Thread(() => {
        for (const use of uses)
            shouldThrow(() => use(restricted), ConcurrentAccessError);
    }).join();

    const outcome = (use, array) => {
        try {
            return JSON.stringify([use(array), array]);
        } catch (error) {
            return String(error);
        }
    };
    for (const use of uses) {
        const array = make();
        Thread.restrict(array);
        shouldBe(outcome(use, array), outcome(use, make()));
    }
}

// In the middle of a loop.
for (const open of [a => a, a => a.values()]) {
    const own = [1, 2, 3];
    let sum = 0;
    for (const x of open(own)) {
        Thread.restrict(own);
        sum += x;
    }
    shouldBe(sum, 6);

    const taken = [1, 2, 3];
    shouldThrow(() => {
        for (const x of open(taken))
            new Thread(() => { Thread.restrict(taken); }).join();
    }, ConcurrentAccessError);
}

// Between the two passes of concat().
{
    const long = new Array(20000).fill(1);
    const state = { array: [2], done: false };
    inParallel(2, t => {
        if (t) {
            for (let i = 0; !Atomics.load(state, "done"); ++i) {
                const array = state.array = [2];
                for (let j = 0; j < i % 2000; ++j) { }
                Thread.restrict(array);
            }
            return;
        }
        try {
            for (let i = 0; i < 2000; ++i) {
                try {
                    shouldBe(long.concat([], state.array).at(-1), 2);
                } catch (error) {
                    if (!(error instanceof ConcurrentAccessError))
                        throw error;
                }
            }
        } finally {
            Atomics.store(state, "done", true);
        }
    });
}

// The loop has to make an iterator to close.
{
    const array = [1, 2, 3];
    let remaining;
    for (const x of array) {
        Thread.restrict(array);
        Object.getPrototypeOf([].values()).return = function () { return remaining = this.next(); };
        break;
    }
    shouldBe(remaining.value, 2);
}
