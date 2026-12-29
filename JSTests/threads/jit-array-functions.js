//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/rounds.js", "caller relative");
load("./resources/meetings.js", "caller relative");

const rounds = Math.max(10, testLoopCount / 500 | 0);
const object = { }, otherObject = { };
const rope = text => text.slice(0, 20) + text.slice(20);
const long = "a string that is long enough to be made as a rope";
let count = 0;
const unique = source => String(source).replace("{", `{ /* ${++count} */`);

for (const [filler, wanted] of [[1, 2], [1.5, 2.5], ["a", "b"], [object, otherObject], ["a", 2]]) {
    const make = length => Object.assign(filled(length, filler), { 1: wanted });

    // A search or a slice sees the array before or after a change.
    for (const change of [a => a.unshift(0.5), a => a.unshift("text"), a => a.unshift(...filled(100, filler)), a => a[1e7] = 0]) {
        atEachNode(`indexOf(${wanted}) with ${change}`, {
            make: () => [make(3), wanted],
            use: unique("use(a, v) { return a.indexOf(v); }"),
            change,
            check: (index, a) => index === 1 || a[index] === wanted,
        });
        atEachNode(`slice() of ${wanted} with ${change}`, {
            make: () => [make(3)],
            use: unique("use(a) { return a.slice(0, 200); }"),
            change,
            check: (copy, a) => [make(3), a].some(state => copy.length === Math.min(200, state.length) && copy.every((x, i) => x === state[i])),
        });
    }

    // Each is one step, so it never misses or doubles an element that moves.
    const findsOnce = optimized("a, v", "const copy = a.slice(); return a.includes(v) && copy.includes(v) && copy.indexOf(v, copy.indexOf(v) + 1) < 0 && copy[copy.length - 1] !== undefined;", func => func(make(20), wanted));
    race(rounds, () => make(200), (array, round) => {
        for (let turn = 0; turn < 200; ++turn) {
            array.reverse();
            if (round >= rounds / 2)
                array.push(filler), array.pop();
        }
    }, array => assert(findsOnce(array, wanted)));
}

// The search that may resolve a rope, in a literal and in an array that can change.
for (const name of ["indexOf", "includes"]) {
    const arrays = [["b", "a", "a string that is long enough to be made as a rope"], ["a", 1, 0.5, null, "a string that is long enough to be made as a rope"], [rope(long), , NaN, -0, 2n ** 70n, object, undefined, long]];
    const values = [long, "a", "b", 1, 0, 0.5, NaN, null, undefined, 2n ** 70n, object, otherObject];
    for (const array of arrays) {
        const compare = (func, turn) => {
            const value = values[turn % values.length], start = [0, 1, -1, -100, 100][turn % 5];
            shouldBe(func(array, value === long ? rope(long) : value, start), Array.prototype[name].call(new Proxy(array, { }), value, start));
        };
        const search = optimized("a, v, start", `return a.${name}(v, start);`, compare);
        for (let turn = 0; turn < 60; ++turn)
            compare(search, turn);
    }
}

// A list of words is searched by hash, whatever the form of the string.
const words = ["", "a", "if", "in", "caf\xe9", "\u03c0\u03b9", "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx", "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"];
const compareWord = (func, turn) => {
    const word = [...words, "it", "\u03c0\u03b1"][turn % 10];
    for (const form of [`.${word}.`.slice(1, -1), `\u03c0${word}.`.slice(1, -1), `\u03c0${word}`.replace(/\u03c0(.?)/, "$1"), [...word].join("")])
        shouldBe(func(words, form), words.findIndex(other => other === word));
};
const findWord = optimized("a, v", "return a.indexOf(v);", compareWord);
for (let turn = 0; turn < 10; ++turn)
    compareWord(findWord, turn);

for (const valueOf of [index => index, String]) {
    const make = () => filled(2, valueOf(1)).fill(valueOf(2), 0, 1);

    // An inlined sort() stores nothing beyond the length or as another shape. One that is a call overwrites what has changed meanwhile.
    for (const [change, results] of [[a => a.unshift(...filled(20, 0)), [`${filled(20, 0)},1,2`, `1,2,${filled(18, 0)},2,1`]], [a => a.shift(), ["1", "2", "1,2"]], [a => a.push(4.5) && a.pop(), ["1,2"]], [a => Object.freeze(a)]]) {
        atEachNode(`sort() with ${change}`, {
            prepare() { },
            make: () => [make(), { }],
            use: unique("use(a) { a.sort((x, y) => x - y); return true; }"),
            change: (a, seen) => (change(a), seen.elements = String(a)),
            check: (result, a, seen) => results ? result === true && results.includes(String(a)) && !(a.length++ in a) : String(a) === seen.elements,
        });
    }
}

atEachNode("a sort() of one element", {
    make: () => [filled(1, 1)],
    use(a) { a.sort((x, y) => x - y); },
    change: a => a[0] = 2,
    check: (result, a) => a[0] === 2,
});

const keys = Array.of(0, 1, 2, 3);
for (const [change, ...outcomes] of [
    [a => a[0] = 0.5, "0.5,1", "0.5,2", "1,2"],
    [a => a.push(3), "1,2,3"],
    [a => ensureArrayStorage(a), "1,2"],
    [a => a.other = 4, "1,2,4"],
]) {
    atEachNode(`a sort() beside ${change}`, {
        prepare() { },
        make: () => [filled(2, 1).fill(2, 0, 1)],
        use(a) { a.sort((x, y) => keys[x | 0] - keys[y | 0]); },
        change,
        check: (result, a) => result === undefined && outcomes.includes(Object.values(a).join()),
    });
}

// A setter that appears on a prototype during a sort() gets the element for its hole.
{
    const realm = createGlobalObject();
    const sort = new realm.Function("currentTier", "during", `
        const a = Array.of("b", "a");
        a.sort((x, y) => (during(a), x < y ? -1 : 1));
        return currentTier();`);
    noInline(sort);
    let isArmed = false, calls = 0;
    const during = a => {
        if (!isArmed)
            return;
        isArmed = false;
        delete a[0];
        Object.defineProperty(realm.Array.prototype, 0, { get: () => "b", set() { ++calls; } });
    };
    noDFG(during);
    noInline(during);
    shouldReachTier("the sort", () => sort(currentTier, during));
    isArmed = true;
    sort(currentTier, during);
    shouldBe(calls, 1);
}

// An exit does not sort again, either behind the inlined code or behind the call for a longer array.
for (const length of [2, 17]) {
    const reverse = () => -1;
    noDFG(reverse);
    atEachNode(`a sort() of ${length} elements that is invalidated`, {
        make: () => [filled(length, 1).fill(2, 0, 1), reverse],
        use(a, reverse) { return a.sort(reverse) === a && folded; },
        change() { },
        check: (result, a) => typeof result === "string" && a.at(-1) === 2,
    });
}

// A hole counts as undefined, and so does what another thread fills it with.
const hasUndefined = optimized("a", "return a.includes(undefined);", func => func(filled(20, "x")));
race(rounds, () => filled(2000, "x").fill(undefined, 3, 4), array => {
    for (let turn = 0; turn < 500; ++turn) {
        delete array[3];
        array[3] = undefined;
    }
}, array => assert(hasUndefined(array)));

// The first change of a literal.
const literal = new Function(`return [${'"x", '.repeat(199)}"wanted"];`);
const hasWanted = optimized("a, v", "return a.includes(v);", func => func(literal(), "wanted"));
race(10 * rounds, literal, array => array.reverse(), array => assert(hasWanted(array, "wanted")));

// An exit for the type of an operand still has the callee.
optimized("a, v, start", "return a.indexOf(v, start) + 1;", func => shouldBe(func([otherObject, object], object, undefined), 2));

// One site that reads and stores arrays of several shapes, and views.
for (const change of [a => a[2] = 0.5, a => a[2] = "text", a => a.push(...filled(100, 1)), a => a[1e7] = 0]) {
    atEachNode(`a polymorphic access with ${change}`, {
        make: () => [filled(3, 1)],
        others: [() => [Int32Array.of(1, 1, 1)], () => [Object.assign(filled(3, 0.5), [1, 1])]],
        use: unique("use(a) { a[0] = a[1] + 1 | 0; return a[0]; }"),
        change,
        check: (result, a) => result === 2 && a[0] === 2,
    });
}

// An append is seen by the next length, and survives a change.
for (const change of [a => a[0] = 0.5, a => a[0] = "text", a => a.length = 0, a => a.name = 1]) {
    atEachNode(`an append with ${change}`, {
        make: () => [Object.assign(filled(4, 1), { length: 2 }), { }],
        use: unique("use(a) { const before = a.length; a[2] = 7; return a.length; }"),
        change: (a, seen) => (seen.hadIt = a[2] === 7, change(a)),
        check: (length, a, seen) => seen.hadIt && !a.length || (length === 3 && a[2] === 7),
    });
}

// The thunks: a push() of several values is one step, and remembers an old array.
for (const valueOf of [index => index, index => index + 0.5, index => ({ index })]) {
    const pushPairs = array => {
        for (let i = 0; i < 100; ++i) {
            const value = valueOf(i);
            array.push(value, value);
        }
    };
    race(rounds, () => [], pushPairs, pushPairs, (array, turns) => {
        shouldBe(array.length, 200 * (turns + 1));
        assert(array.every((value, i) => value === array[i ^ 1]));
    });
    // This thread goes on for as long as the other does, and the other waits for it to begin.
    const pushAndPop = state => {
        for (let i = 0; i < 2000; ++i) {
            state.array.push(state.value);
            shouldBe(state.array.pop(), state.value);
        }
        state.hasBegun = true;
    };
    noDFG(pushAndPop);
    race(rounds, () => ({ array: [], value: valueOf(1), hasBegun: false }), state => {
        while (!Atomics.load(state, "hasBegun")) { }
        pushAndPop(state);
    }, pushAndPop, state => shouldBe(state.array.pop(), undefined));

    for (const values of [[], filled(8, 2), filled(9, 2), [2, 2.5], [2, -0], [2, NaN], [2, "text"]]) {
        const array = Object.assign(filled(20, valueOf(1)), { length: 1 });
        shouldBe(array.push(...values), 1 + values.length);
        assert(values.toReversed().every(value => Object.is(array.pop(), value)));
    }
}
const old = Object.assign(filled(5000, object), { length: 4950 });
for (let index = 0; index < 5; ++index) {
    edenGC();
    old.push({ index }, { index });
    edenGC();
    Array.from({ length: 2000 }, () => ({ index: -1 }));
    shouldBe(old.at(-2).index + old.at(-1).index, 2 * index);
}

// A new array needs no write, until a setter could have handed it to another thread.
const pushes = 10 * testLoopCount;
const shared = { array: null, thread: null };
Object.defineProperty(Array.prototype, -1, {
    set() {
        shared.thread = new Thread(() => {
            shared.array = this;
            for (let i = 0; i < pushes; ++i)
                this.push(1);
        });
        while (Atomics.load(shared, "array") !== this) { }
    },
});
const build = optimized("index, n", "const a = [n]; a[index] = 1; for (let i = 0; i < n; ++i) a.push(1); return a;", (func, turn) => func(turn % 40, 3));
const built = build(-1, pushes);
shared.thread.join();
shouldBe(built.length, 2 * pushes + 1);

// The length of a literal is folded only if nothing can change it.
optimized("x", "const a = [x, x], b = [x, x], c = [x]; b[2] = x; c[0] = a; c[0].pop(); return a.length + 10 * b.length + 100 * c.length;", (func, turn) => shouldBe(func([turn]), 131));
