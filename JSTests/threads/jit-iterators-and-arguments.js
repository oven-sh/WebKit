//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/rounds.js", "caller relative");
load("./resources/meetings.js", "caller relative");

const loops = ["for (const x of iterator)", "for (let x; (x = iterator.next().value) !== undefined;)"];
for (const loop of loops) {
    // An exit makes an iterator that was never allocated, with the index that it has got to.
    const sumOwn = optimized("a", `const iterator = a.values(); let sum = 0; ${loop} sum += x; return sum;`, func => func(Array.of(1, 2, 3, 4)));
    shouldBe(sumOwn(Array.of(1, 2, 2 ** 31 - 1, 4)), 2 ** 31 + 6);

    // A getter runs once, though it steps the iterator itself.
    for (const trainsWithGetter of [false, true]) {
        const run = func => {
            let calls = 0;
            const array = Object.defineProperty([1, 2, 3, 4], 1, { get: () => (++calls, iterator.next(), 100) });
            const iterator = array.values();
            shouldBe(func(iterator), 105);
            shouldBe(calls, 1);
        };
        run(optimized("iterator", `let sum = 0; ${loop} sum += x; return sum;`, trainsWithGetter ? run : func => func(Array.of(1, 2, 3).values())));
    }
}

optimized("iterator", "return iterator.next();", func => {
    let reads = 0;
    const iterator = Array.prototype.values.call({ 0: "a", get length() { return ++reads && 1; } });
    shouldBe(JSON.stringify([func(iterator), func(iterator), func(iterator), reads]), '[{"value":"a","done":false},{"done":true},{"done":true},2]');
});

// A length that steps the iterator is read once for each step, and the outer step keeps its index.
for (const withLength of [read => ({ get length() { return read(); } }), read => ({ length: { valueOf: read } }), read => new Proxy({ }, { get: read })]) {
    optimized("iterator", "return iterator.next().value;", func => {
        let reads = 0;
        const iterator = Array.prototype.keys.call(withLength(() => (++reads === 1 && (func(iterator), func(iterator)), 5)));
        shouldBe(String([func(iterator), func(iterator), reads]), "0,1,4");
    });
}

// The FTL makes no pair for an entry that is taken apart, and no result for a step.
for (const loop of ["for (const [index, x] of array.entries()) sum += index & x;", "for (const index of Array.prototype.keys.call({ length: array.length })) sum += index & 1;"]) {
    const sum = optimized("array", `let sum = 0; ${loop} return sum;`, func => func(filled(20, 1)));
    const array = filled(20000, 1), before = $vm.heapTotalBytesAllocated();
    shouldBe(sum(array), array.length / 2);
    assert(requiredTier < 3 || $vm.heapTotalBytesAllocated() - before < 8 * array.length, `${loop} allocates`);
}

// An iterator ends only where its array does, even if that has got another butterfly meanwhile.
atEachNode("the end of an iterator", {
    make() {
        const array = Array.of(1, 1);
        return [array.values(), array, { }];
    },
    use(iterator) {
        let count = 0;
        for (const x of iterator)
            count += x;
        return count;
    },
    change(iterator, array, other) {
        array.push(...filled(100, 1));
        other.count = [1, 2, 3].filter(() => !iterator.next().done).length;
    },
    // The loop may end in front of the push(), or take all that it has added.
    check: (count, iterator, array, other) => other.count ? count + other.count + [...iterator].length === 102 : count === 2 || count === 102,
});

// A parameter and its element of `arguments` are one place, for any thread.
for (const capture of ["", "(() => a);"]) {
    const sloppy = new Function("a", "box", `${capture} box.args = arguments; a = a + 1; box.step(); return a + 10 * arguments[0] + 100 * currentTier();`);
    noInline(sloppy);
    const box = { step() { this.run(() => this.args[0]++); }, run: func => func() };
    noInline(box.step);
    shouldReachTier("arguments", () => sloppy(1, box) / 100 | 0);
    box.run = func => new Thread(func).join();
    shouldBe(sloppy(1, box) % 100, 33);
}
