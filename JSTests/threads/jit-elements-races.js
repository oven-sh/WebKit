//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
//@ requireOptions("-e", "globalThis.hasWeakMemoryOrder=true") if $architecture != "x86_64"
load("./resources/rounds.js", "caller relative");

const size = 200;
const rounds = Math.max(30, testLoopCount / 100 | 0);
const reshape = (array, round) => [
    () => array.push(0.5),
    () => array.push("text"),
    () => array.push(...array, ...array),
    () => array.name = 1,
    () => array[1e7] = array[0],
][round % 5]();

for (const value of [7, 7.5, "seven"]) {
    const compile = body => optimized("a, v", body, func => func(filled(size, value), value));

    // Nothing is read as another shape, or through a header that has moved.
    const allAre = compile(`for (let i = 0; i < ${size / 2}; ++i) { if (a[i] !== v) return false; } return true;`);
    race(rounds, () => filled(size, value), (array, round) => round % 6 ? reshape(array, round) : array.shift(), array => assert(allAre(array, value)));

    // No store goes to a butterfly that has been copied or converted.
    const other = value + 1;
    const replace = compile(`let kept = 0; for (let i = 0; i < ${size}; ++i) { kept += a[i] === v; a[i] = v; } return kept;`);
    const valueOf = turn => turn % 2 ? value : other;
    race(rounds, () => filled(size, value), reshape, (array, turn) => shouldBe(replace(array, valueOf(turn)), 0), (array, turns) => assert(array.slice(0, size).every(x => x === valueOf(turns - 1))));

    // push() and pop() are single steps.
    const pushAndPop = compile(`for (let i = 0; i < 50; ++i) { a.push(v); a.push(v); if (a.pop() !== v || a.pop() !== v) return false; } return true;`);
    race(rounds, () => filled(size, value), array => filled(size, value).forEach(x => array.push(x)), array => assert(pushAndPop(array, value)), array => shouldBe(array.filter(x => x === value).length, 2 * size));

    // A loop sees another thread's write.
    for (const [test, change] of [["a[0] === v", array => array[0] = other], [`a.length === ${size}`, array => array.pop()], ["0 in a", array => delete array[0]]]) {
        const wait = optimized("a, v, step", `for (let i = 0; ${test} && i < 3; i += step) { }`, func => func(filled(size, value), value, 1));
        race(3, () => filled(size, value), change, array => wait(array, value, 0));
    }
}

for (const valueOf of [index => index, String]) {
    const make = length => Object.assign(filled(length, valueOf(0)), Array.from({ length }, (_, index) => valueOf(length - index)));

    // A spread is one step.
    const sum = optimized("a", "let sum = 0; for (const x of [...a]) sum += +x; return sum;", func => func(make(30)));
    race(rounds, () => make(30), array => {
        for (let turn = 0; turn < 5000; ++turn)
            array.reverse();
    }, array => shouldBe(sum(array), 465));
    for (const length of [1, 32, 33])
        shouldBe(sum(make(length)), length * (length + 1) / 2);

    // So is a shift().
    const drain = optimized("a", "let sum = 0; for (let x; x = a.shift();) sum += +x; return sum;", func => func(make(10)));
    race(rounds, () => ({ array: make(100), theirs: 0, mine: 0 }), state => state.theirs = drain(state.array), state => state.mine += drain(state.array), state => shouldBe(state.mine + state.theirs, 5050));
}

// Two tests of one array can find different shapes.
optimized("a, flags", `const first = a[0]; flags[0] = first; while (!${hasWeakMemoryOrder ? "Atomics.load(flags, 1)" : "flags[1]"}) { } return a[0];`, func => race(1,
    () => ({ array: Object.assign(Array.of(1, 2), { name: 1 }), flags: new Int32Array(2) }),
    ({ array, flags }) => {
        while (!flags[0]) { }
        array[0] = "text";
        if (hasWeakMemoryOrder)
            Atomics.store(flags, 1, 1);
        else
            flags[1] = 1;
    },
    ({ array, flags }, turn) => turn || shouldBe(func(array, flags), "text")));

// Threads that share an iterator get each index once.
const drain = optimized("iterator", "let sum = 0; for (const index of iterator) sum += index; return sum;", func => func(filled(size, 0).keys()));
race(rounds, () => ({ iterator: new Array(10 * size).keys(), theirs: 0, mine: 0 }),
    state => state.theirs = [...state.iterator].reduce((sum, index) => sum + index, 0),
    state => state.mine += drain(state.iterator),
    state => shouldBe(state.mine + state.theirs, 5 * size * (10 * size - 1)));

const indices = Array.from({ length: 10 * size }, (_, index) => index);
const view = new Int32Array(indices);
for (const [iterate, loop] of [
    [() => indices.keys(), "for (const index of iterator)"],
    [() => indices.values(), "for (const index of iterator)"],
    [() => indices.entries(), "for (const [, index] of iterator)"],
    [() => view.values(), "for (const index of iterator)"],
    [() => Array.prototype.keys.call({ length: indices.length }), "for (const index of iterator)"],
    [() => Array.prototype.values.call(new Proxy(indices, { })), "for (const index of iterator)"],
    [() => indices.values(), "for (let index; (index = iterator.next().value) !== undefined;)"],
]) {
    const drain = optimized("iterator", `let sum = 0; ${loop} sum += index; return sum;`, func => func(iterate()));
    race(rounds, () => ({ iterator: iterate(), theirs: 0, mine: 0 }),
        state => state.theirs = drain(state.iterator),
        state => state.mine += drain(state.iterator),
        state => shouldBe(state.mine + state.theirs, 5 * size * (10 * size - 1)));
}

// A restricted array shows no other thread its length or its elements.
const restricted = new Thread(() => Thread.restrict(Array.of(1, 2, 3))).join();
for (const expression of ["a.length", "a[0]", "a[0] = 1", "a.push(1)", "a.pop()"]) {
    const own = Thread.restrict(Array.of(1, 2, 3));
    const func = optimized("a", `return ${expression};`, func => func(own));
    shouldThrow(() => func(restricted), ConcurrentAccessError);
}
