//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");
load("./resources/optimized.js", "caller relative");

const copy = (func, tag) => (0, eval)(`(${func}) // ${tag}`);

// next() of an iterator that only this frame has.
{
    const map = new Map([[1, "a"], [2, "b"]]), set = new Set([3]), empty = new Map;
    runOptimized(() => {
        shouldBe(map.keys().next().value, 1);
        shouldBe(map.values().next().value, "a");
        shouldBe(set.values().next().value, 3);
        shouldBe(map.entries().next().value.join(), "1,a");
        shouldBe(set.entries().next().value.join(), "3,3");
        shouldBe(Array.from(map).join(" "), "1,a 2,b");
        shouldBe(Array.from("a\u{10000}b").length + Array.from(empty).length, 3);
        const { value, done } = empty.values().next();
        assert(value === undefined && done === true);
        return currentTier() >= requiredTier;
    });
}

// One site for every kind, up to the end.
for (const table of [new Map([[1, "a"]]), new Set([1])]) {
    const next = copy(iterator => (globalThis.last = iterator.next(), currentTier()), table.constructor.name);
    noInline(next);
    raceOptimized(2000, i => {
        const kind = ["keys", "values", "entries"][i % 3], iterator = table[kind]();
        next(iterator);
        shouldBe(JSON.stringify(last), JSON.stringify({ value: [...table[kind]()][0], done: false }));
        const tier = next(iterator);
        assert(last.done && last.value === undefined);
        return tier >= requiredTier;
    });
}

// Threads that share an iterator get each element once.
const numbers = Array.from({ length: 64 }, (_, i) => i);
for (const make of [
    () => new Map(numbers.map(i => [i, -1])).keys(),
    () => new Map(numbers.map(i => [~i, i])).values(),
    () => new Set(numbers).values(),
    () => new Map(numbers.entries()).entries(),
    () => String.fromCodePoint(...numbers.map(i => i & 1 ? 0x10000 + i : i))[Symbol.iterator](),
    () => (function () { return arguments[Symbol.iterator](); })(...numbers),
    () => (function () { "use strict"; return arguments[Symbol.iterator](); })(...numbers),
    () => Array.prototype.values.call({ ...numbers, length: 64 }),
    () => Array.prototype.values.call(Object.create({ ...numbers, length: "64" })),
    () => Array.prototype.values.call(Object.create(new Proxy(numbers, { }))),
]) {
    const rounds = [], box = { };
    const begin = () => rounds.push(box.round = { iterator: make(), seen: new Int32Array(64) });
    begin();
    const take = copy((box, begin) => (i, thread) => {
        const { iterator, seen } = box.round, { value, done } = iterator.next();
        if (!done)
            shouldBe(Atomics.add(seen, typeof value === "string" ? value.codePointAt(0) & 63 : typeof value === "object" ? value[1] : value, 1), 0);
        else if (!thread)
            begin();
        return currentTier() >= requiredTier;
    }, JSON.stringify(`${make}`))(box, begin);
    raceOptimized(3000, take, take, take);
    assert(rounds.slice(0, -1).every(({ seen }) => seen.every(count => count === 1)));
}

// A length that runs JavaScript is read once for a step, also if that steps the same iterator.
for (const wrap of [get => ({ get length() { return get(); } }), get => ({ length: { valueOf: get } }), get => new Proxy({ }, { get })]) {
    raceOptimized(200, i => {
        let reads = 0;
        const iterator = Array.prototype.keys.call(wrap(() => {
            for (let steps = reads++ ? 0 : i & 3; steps--;)
                iterator.next();
            return 2;
        }));
        shouldBe(iterator.next().value, 0);
        shouldBe(reads, 1 + (i & 3));
        shouldBe(iterator.next().value, (i & 3) === 3 ? undefined : 1);
        return currentTier() >= requiredTier;
    });
}

// return() of a generator in each state.
{
    function* count(log) {
        try {
            yield 1;
            shouldThrow(() => log.generator.return(), TypeError);
            yield 2;
        } finally {
            ++log.ends;
            if (log.goesOn)
                yield 3;
        }
    }
    const show = ({ value, done }) => `${value} ${done}`;
    runOptimized(i => {
        const log = { ends: 0, goesOn: false, generator: null };
        const [first] = count(log);
        shouldBe(first + log.ends, 2);
        shouldBe(show(count(log).return(5)), "5 true");
        const generator = log.generator = count(log);
        generator.next();
        if (!(i & 15))
            generator.next();
        log.goesOn = true;
        shouldBe([generator.return(6), generator.next(7), generator.return(8), generator.next(9)].map(show).join(), "3 false,6 true,8 true,undefined true");
        shouldBe(log.ends, 2);
        return currentTier() >= requiredTier;
    });
}

// Each thread has its own lastIndex behind a cache, and in a sticky exec() that fails at its first character.
{
    const digits = /\d+/y, text = "ab12", others = [digits, { lastIndex: 0 }, { a: 0, lastIndex: 0 }];
    const store = (object, value) => { "use strict"; object.lastIndex = value; };
    const load = object => object.lastIndex;
    noInline(store);
    noInline(load);
    const step = (i, thread) => {
        const start = i + thread & 3;
        store(others[i % 3], load(others[i % 3]));
        store(digits, start);
        shouldBe(load(digits), start);
        shouldBe(digits.exec(text)?.[0], start < 2 ? undefined : text.slice(start));
        shouldBe(load(digits), start < 2 ? 0 : 4);

        shouldBe(/\d/g.test(i & 1 ? text : "ab"), !!(i & 1));
        shouldBe(/\d/g.exec(text).index, 2);
        const kept = /\d/g;
        kept.test(text);
        shouldBe(kept.lastIndex, 3);
        return currentTier() >= requiredTier;
    };
    raceOptimized(5000, step, step, step);

    const restricted = /a/g;
    store(restricted, 1);
    new Thread(() => Thread.restrict(restricted)).join();
    shouldThrow(() => load(restricted), ConcurrentAccessError);
    shouldThrow(() => store(restricted, 1), ConcurrentAccessError);
    store(digits, 0);
    Object.freeze(digits);
    shouldThrow(() => store(digits, 0), TypeError);
}
