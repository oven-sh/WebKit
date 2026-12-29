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

// One change of the object for each round. Whatever it is, no number is handed out twice and no other property is touched.
// If the property stays, no addition is lost either. A definition makes later rounds lock, so each has a name of its own.
{
    const grow = object => {
        for (let i = 0; i < 150; ++i)
            object["p" + i] = -1;
    };
    const changes = [
        (object, name) => { delete object[name]; object.other = -1; },
        (object, name) => { grow(object); delete object[name]; object.other = -1; $vm.flattenDictionaryObject(object); },
        (object, name) => Object.defineProperty(object, name, { get: () => -1 }),
        (object, name) => Object.defineProperty(object, name, { enumerable: false }),
        (object, name) => Object.defineProperty(object, name, { writable: false }),
        (object, name) => { delete object.first; grow(object); $vm.flattenDictionaryObject(object); },
        (object, name) => Atomics.add(object, name, { valueOf: () => 0 }),
        (object, name) => Atomics.add(Object.getPrototypeOf(Object.create(object)), name, 0),
        grow,
    ];
    const take = (object, name, taken) => {
        try {
            for (let i = 0; i < 50; ++i) {
                const number = Atomics.add(object, name, 1);
                taken.push(number);
                assert(Atomics.load(object, name) > number);
            }
        } catch (error) {
            if (!(error instanceof TypeError))
                throw error;
        }
        return currentTier();
    };
    noInline(take);

    const rounds = Array.from({ length: changes.length * Math.min(testLoopCount / 10, 100) }, (_, i) => {
        const name = "count" + i, object = { first: -1, [name]: 0, last: -1 };
        return { name, object: i & 1 ? object : withButterfly(object), taken: [[], []], started: 0, isChanged: false };
    });
    const threads = [0, 1].map(thread => new Thread(() => {
        try {
            shouldReachTier("Atomics", () => take({ count: 0 }, "count", []));
            for (const round of rounds) {
                take(round.object, round.name, round.taken[thread]);
                Atomics.add(round, "started", 1);
                Atomics.notify(round, "started");
                for (let left = 40; left-- && !Atomics.load(round, "isChanged");)
                    take(round.object, round.name, round.taken[thread]);
                Atomics.wait(round, "isChanged", false);
            }
        } finally {
            for (const round of rounds) {
                Atomics.add(round, "started", 1);
                Atomics.notify(round, "started");
            }
        }
    }));
    rounds.forEach((round, i) => {
        for (let started, spins = 0; (started = Atomics.load(round, "started")) < 2;) {
            if (++spins > 10000)
                Atomics.wait(round, "started", started);
        }
        changes[i % changes.length](round.object, round.name);
        Atomics.store(round, "isChanged", true);
        Atomics.notify(round, "isChanged");
    });
    threads.forEach(thread => thread.join());
    rounds.forEach(({ object, name, taken }, i) => {
        const numbers = Int32Array.from(taken[0].concat(taken[1])).sort(), change = changes[i % changes.length];
        assert(numbers.every((number, index) => number === index), `${change}`);
        assert(object[name] === (i % changes.length < 2 ? undefined : i % changes.length === 2 ? -1 : numbers.length), `${change}`);
        assert(Object.entries(object).every(([key, value]) => key === name || value === (key.length > 1 ? -1 : 0)), `${change}`);
    });
}

// A compareExchange() that fails only loads, wherever the property is. It still refuses what it could not change.
for (const [make, key] of [
    [() => ({ turn: 0 }), "turn"],
    [() => Object.assign({ a: 1 }, { b: 1, c: 1, d: 1, e: 1, f: 1, g: 1, turn: 0 }), "turn"],
    [() => Object.assign([], { turn: 0 }), "turn"],
    [() => [0, 1], 0],
    [() => [0, 0.5], 0],
    [() => [0, { }], 0],
    [() => ({ 0: 0 }), 0],
    [() => ({ 1e8: 0 }), 1e8],
    [() => $vm.toUncacheableDictionary({ turn: 0 }), "turn"],
]) {
    const object = make(), guarded = { count: 0 }, counts = new Int32Array(3);
    const takeTurn = (i, thread) => {
        if (Atomics.compareExchange(object, key, thread, -1) === thread) {
            shouldBe(guarded.count++ % 3, thread);
            ++counts[thread];
            shouldBe(Atomics.load(object, key), -1);
            Atomics.store(object, key, (thread + 1) % 3);
        }
        return currentTier() >= requiredTier;
    };
    raceOptimized(2000, takeTurn, takeTurn, takeTurn);
    shouldBe(guarded.count, counts[0] + counts[1] + counts[2]);

    const fail = object => Atomics.compareExchange(object, key, 5, 6);
    shouldBe(fail(Object.seal(make())), 0);
    shouldBe(Atomics.load(Object.freeze(make()), key), 0);
    shouldThrow(() => fail(Object.freeze(make())), TypeError);
    shouldThrow(() => fail(Object.defineProperty(make(), key, { writable: false })), TypeError);
    shouldThrow(() => fail(Object.defineProperty(make(), key, { get: () => 0 })), TypeError);
    shouldThrow(() => fail(Object.create(make())), TypeError);
    const restricted = new Thread(() => Thread.restrict(make())).join();
    shouldThrow(() => fail(restricted), ConcurrentAccessError);
    shouldThrow(() => Atomics.load(restricted, key), ConcurrentAccessError);
    delete object[key];
    shouldThrow(() => Atomics.load(object, key), TypeError);
}
