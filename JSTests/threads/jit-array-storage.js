//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/rounds.js", "caller relative");

const size = 300;
const rounds = Math.max(10, testLoopCount / 500 | 0);
const repeated = (length, value) => new Array(length).fill(value);

function test(indexingMode, make) {
    shouldBe($vm.indexingMode(make(7)), indexingMode);

    // Nothing is read through a header that has moved, or stored into a vector that has been copied.
    const allAre = optimized("a, v", `for (let i = 0; i < ${size / 2}; ++i) { if (a[i] !== v || !(i in a) || a.length < ${size / 2} || a.length > ${size + 50}) return false; } return true;`, func => func(make(7), 7));
    race(rounds, () => make(7), array => {
        for (let turn = 0; turn < 100; ++turn)
            array.shift();
        array.unshift(...repeated(120, 7));
    }, array => assert(allAre(array, 7)));

    const replace = optimized("a, v", `let kept = 0; for (let i = 0; i < ${size / 2}; ++i) { kept += a[i] === v; a[i] = v; } return kept;`, func => func(make(7), 8));
    race(10 * rounds, () => make(7), array => {
        for (let turn = 0; turn < 1000; ++turn)
            array.push(1);
    }, (array, turn) => shouldBe(replace(array, turn % 2), 0));

    // A store remembers an old array.
    const old = make({ });
    const store = optimized("a, index", "a[1] = { index };", func => func(old, 0));
    for (let index = 0; index < 5; ++index) {
        edenGC();
        store(old, index);
        edenGC();
        Array.from({ length: 2000 }, () => ({ index: -1 }));
        shouldBe(old[1].index, index);
    }

    // A slot beyond the length is not simply overwritten.
    const storeAt = optimized("a, i", "a[i] = 1;", func => func(old, 0));
    old.pop();
    storeAt(old, size - 1);
    shouldBe(old.length, size);

    // What is restricted to another thread has no length and no elements.
    for (const body of ["return a.length;", "return a[1];", "a[1] = 1;"]) {
        const use = optimized("a", body, func => func(make(7)));
        const restricted = new Thread(() => Thread.restrict(make(7))).join();
        shouldThrow(() => use(restricted), ConcurrentAccessError);
    }
}

test("ArrayWithArrayStorage", value => {
    const array = repeated(size, value);
    ensureArrayStorage(array);
    return array;
});

// An accessor for an index on any prototype gives all arrays a SlowPutArrayStorage, whose holes are not overwritten.
const seen = [];
const prototype = Object.create(Array.prototype);
Object.create(prototype);
Object.defineProperty(prototype, 1, { get: () => "inherited", set(value) { seen.push(value); } });
test("ArrayWithSlowPutArrayStorage", value => repeated(size, value));

const swap = optimized("a, v", "const old = a[1]; a[1] = v; return old;", func => func([1, 2, 3], 1));
const store = optimized("a, v", "a[1] = v;", func => func([1, 2, 3], 1));
shouldBe(swap(Object.setPrototypeOf([1, , 3], prototype), "first"), "inherited");
store(Object.setPrototypeOf([1, , 3], prototype), "second");
shouldBe(String(seen), "first,second");
