//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");
load("./resources/optimized.js", "caller relative");

const withButterfly = properties => Object.assign({ a: 0, b: 0, c: 0, d: 0, e: 0, f: 0 }, { g: 0, h: 0, i: 0 }, properties);

// Each operation on each pair of values gives what it does on the property of a function, which has no fast path.
{
    const values = [0, -0, 1, -1, 2 ** 31 - 1, -(2 ** 31), 0.5, NaN, "ab", ["a", "b"].join(""), 5n, BigInt("5"), null, undefined, true, { }, Symbol()];
    for (const name of ["load", "store", "exchange", "compareExchange", "add", "sub", "and", "or", "xor"]) {
        const perform = new Function("object", "operand", "state", `state.result = Atomics.${name}(object, "x", operand, state); return currentTier();`);
        noInline(perform);
        const outcome = (object, action) => {
            try {
                return [action(object), object.x];
            } catch (error) {
                return [error.name, object.x];
            }
        };
        const state = { result: 0 };
        const compare = () => {
            for (const x of values) {
                for (const operand of values) {
                    const expected = outcome(Object.assign(() => { }, { x }), object => Atomics[name](object, "x", operand, state));
                    for (const object of [{ x }, withButterfly({ x })]) {
                        const actual = outcome(object, object => (perform(object, operand, state), state.result));
                        assert(actual.every((value, i) => Object.is(value, expected[i])), name);
                    }
                }
            }
        };
        compare();
        shouldReachTier(name, () => perform({ x: 1 }, 1, state));
        compare();
        shouldThrow(() => perform({ y: 1 }, 1, state), TypeError);
        shouldThrow(() => perform(new Thread(() => Thread.restrict({ x: 1 })).join(), 1, state), ConcurrentAccessError);
    }
}

// No addition is lost, whichever way each thread takes, and while the object grows.
for (const counter of [{ sum: 0 }, withButterfly({ sum: 0 }), { sum: 2 ** 31 - 1000 }]) {
    const counts = [counter.sum, 0, 0], one = { valueOf: () => 1 };
    const add = (i, thread) => {
        Atomics.add(counter, "sum", 1);
        ++counts[thread];
        return currentTier() >= requiredTier;
    };
    raceOptimized(20000, add, add, (i, thread) => {
        Atomics.add(counter, "sum", one);
        counter["p" + (i >> 9 & 31)] = ++counts[thread];
        return true;
    });
    shouldBe(counter.sum, counts[0] + counts[1] + counts[2]);
}

// A stack in an old object keeps its young nodes.
{
    const stack = { head: null }, counts = [0, 0, 0];
    fullGC();
    const push = (i, thread) => {
        const node = { next: null, thread };
        do
            node.next = Atomics.load(stack, "head");
        while (Atomics.compareExchange(stack, "head", node.next, node) !== node.next);
        ++counts[thread];
        if (!(i & 4095))
            edenGC();
        return currentTier() >= requiredTier;
    };
    raceOptimized(20000, push, push, push);
    for (let node = stack.head; node; node = node.next)
        --counts[node.thread];
    shouldBe(counts.join(), "0,0,0");
}

// Nothing changes a frozen object. Each round has another name, since only the first freeze finds stores without the lock.
for (let round = 0; round < Math.min(testLoopCount / 10, 100); ++round) {
    const name = "frozen" + round, object = { [name]: 0 }, shared = { ready: 0 };
    const add = new Function("object", `for (let i = 0; i < 100; ++i) Atomics.add(object, "${name}", 1); return currentTier();`);
    noInline(add);
    const threads = [0, 1].map(() => new Thread(() => {
        try {
            if (!(round % 10))
                shouldReachTier(name, () => add(object));
        } finally {
            Atomics.add(shared, "ready", 1);
        }
        shouldThrow(() => { for (;;) add(object); }, TypeError);
    }));
    while (Atomics.load(shared, "ready") < 2) { }
    const value = Object.freeze(object)[name];
    threads.forEach(thread => thread.join());
    shouldBe(object[name], value);
}
