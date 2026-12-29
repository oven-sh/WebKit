//@ skip unless $jitTests and supportsJSThreads?
//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--useDollarVM=1", "--useDFGJIT=0", "--useConcurrentJIT=0")
//@ run("default")
//@ run("validate-locks", "--validateCellLocks=2")
//@ run("small-heap", "--gcMaxHeapSize=2000000", "--scribbleFreeCells=true")
//@ run("sleep-around-locks", "--sleepAroundThreadLocks=20", "-e", "var only = 'global-read'")
load("./resources/harness.js", "caller relative");

// The opcodes of the Baseline JIT that use the heap without a property cache.
var only;
function test(name, func)
{
    if (!only || only === name)
        func();
}

// Called on $vm.baselineJITTrue, the function only says whether it is compiled.
function define(parameters, body, realm = globalThis)
{
    return new realm.Function(parameters, `if (typeof this === "function") return !!this(); ${body}`);
}

// Each thread tiers up by itself.
function compile(func)
{
    for (let i = 0; !func.call($vm.baselineJITTrue); ++i)
        assert(i < 1e4, "did not reach the Baseline JIT");
    return func;
}

// The first thread calls change() once the others have called prepare(). They keep calling use() until that is over.
function whileInUse(prepare, use, change)
{
    const state = { preparing: 3, isDone: false };
    inParallel(4, thread => {
        if (!thread) {
            for (let preparing; preparing = Atomics.load(state, "preparing");)
                Atomics.wait(state, "preparing", preparing);
            try {
                return change();
            } finally {
                state.isDone = true;
            }
        }
        try {
            prepare();
        } finally {
            Atomics.sub(state, "preparing", 1);
            Atomics.notify(state, "preparing");
        }
        do {
            use();
        } while (!state.isDone);
    });
}

function race(count, make, func, change)
{
    let current = make();
    whileInUse(() => {
        func(current);
        compile(func);
    }, () => func(current), () => {
        for (let i = 0; i < count; ++i) {
            current = make();
            for (let spins = i % 200; spins--;) { }
            change(current, i);
        }
    });
}

function shouldKeepNewCell(store, load)
{
    for (let round = 0; round < 5; ++round) {
        fullGC();
        store(round);
        edenGC();
        for (let i = 0; i < 2000; ++i)
            ({ round: -1 });
        shouldBe(load().round, round);
    }
}

// The last property is in the cell of the small objects, and in the butterfly of the large ones.
for (const size of [2, 12]) {
    const keys = Array.from({ length: size }, (_, i) => "p" + i);
    const last = keys.at(-1);
    const make = () => {
        const object = { };
        for (const key of keys)
            object[key] = 1;
        return object;
    };
    const onLastKey = body => define("object", `for (const key in object) { for (let i = key === "${last}" ? 50 : 0; i--;) { ${body} } }`);

    test("for-in-read", () => {
        const get = () => 1;
        race(20000, make, onLastKey(`const value = object[key]; if (value !== 1 && value !== undefined) throw new Error("read another slot's value");`), (object, i) => {
            if (i & 1)
                Object.defineProperty(object, last, { get });
            else {
                delete object[last];
                Object.defineProperty(object, "other", { value: 2 });
            }
        });
    });

    test("for-in-write", () => {
        const old = make();
        shouldKeepNewCell(compile(define("object, round", `for (const key in object) object[key] = { round };`)).bind(null, old), () => old[last]);

        const frozen = [];
        race(10000, make, onLastKey(`object[key] = i;`), object => {
            Object.defineProperty(object, last, { value: -1, writable: false });
            frozen.push(object);
        });
        for (const object of frozen)
            shouldBe(object[last], -1);
    });
}

// A global object has cacheable properties for only so many changes, so each race has a realm of its own.
function raceOnGlobal(body, change, check)
{
    for (let round = 0; round < 150; ++round) {
        const realm = createGlobalObject();
        const func = define("", `for (let i = 0; i < 200; ++i) { ${body} }`, realm);
        // A name that is unresolved when it is compiled goes through a thunk.
        if (round & 1)
            realm.variable = 1;
        whileInUse(() => {
            compile(func);
            realm.variable = 1;
            func();
        }, func, () => {
            // A new structure sends the other threads to the operation, which then races with the change.
            for (let i = round & 2 ? round % 8 : 0; i--;)
                Object.defineProperty(realm, "variable", { enumerable: !!(i & 1) });
            change(realm);
        });
        check?.(realm);
    }
}

test("global-read", () => {
    raceOnGlobal(`if (variable !== 1) throw new Error("read an accessor as a value");`, realm => Object.defineProperty(realm, "variable", { get: () => 1 }));
});

test("global-write", () => {
    const realm = createGlobalObject();
    shouldKeepNewCell(compile(define("round", `variable = { round };`, realm)), () => realm.variable);

    raceOnGlobal(`variable = i;`, realm => Object.defineProperty(realm, "variable", { value: -1, writable: false }), realm => shouldBe(realm.variable, -1));
});

test("atoms", () => {
    const table = { "a constant string": 1 };
    const halves = ["a constant", " string"];
    race(300000, () => halves.join(""), define("string", `
        for (let i = 0; i < 10; ++i) {
            const isEqual = string === "a constant string";
            if (!isEqual || string !== "a constant string")
                throw new Error("unequal to its own text");
            switch (string) {
            case "one":
            case "another":
            default:
                throw new Error("took the wrong case");
            case "a constant string":
            }
        }`), string => table[string]);
});

test("strings-of-other-threads", () => {
    const strings = inParallel(2, () => ["ab".slice(2), [].join(), "ab"[1], "ab"[0] + "\u1234\u{1F600}"]).flat();
    const func = define("string", `
        const result = [string ? 1 : 0];
        switch (string) { case "a": case "c": break; case "b": result.push("case"); }
        for (const character of string)
            result.push(character);
        return result.join();`);
    inParallel(3, () => shouldBe(strings.map(compile(func)).join(" ") + " ", "0 0 1,case,b 1,a,\u1234,\u{1F600} ".repeat(2)));
});

test("comparisons", () => {
    let log;
    const primitives = [1, 1.5, NaN, -0, "", "1", "ab", ["a", "b"].join(""), "a\u1234", 1n, 2n ** 70n, true, null, undefined, Symbol()];
    const values = [...primitives, ...primitives.map((value, index) => ({ valueOf() { log.push(index); return value; } })), { valueOf() { throw new RangeError; } }];
    const outcome = (func, a, b) => {
        log = [];
        try {
            return `${func(a, b)} ${log}`;
        } catch (error) {
            return `${error} ${log}`;
        }
    };
    let serial = 0;
    for (const operator of ["<", "<=", ">", ">="]) {
        const compiled = compile(define("a, b", `return a ${operator} b;`));
        for (const a of values) {
            for (const b of values)
                shouldBe(outcome(compiled, a, b), outcome(new Function("a, b", `assert($vm.llintTrue(), ${serial++}); return a ${operator} b;`), a, b));
        }
    }
});

test("allocation", () => {
    const Point = define("owner, index", `this.owner = owner; this.index = index; assert(index !== 49999 || $vm.baselineJITTrue());`);
    const fill = define("Point, owner", `
        const objects = [];
        for (let index = 0; index < 50000; ++index)
            objects.push(index & 1 ? new Point(owner, index) : { owner, index });
        return objects;`);
    new Point;
    inParallel(4, thread => {
        compile(fill);
        for (let round = 0; round < 4; ++round) {
            fill(Point, thread).forEach((object, index) => assert(object.owner === thread && object.index === index));
            Point.prototype = { };
        }
    });
});

test("regexp-literal", () => {
    const regExp = compile(define("", `return /a/g;`))();
    const text = "a".repeat(20000);
    inParallel(4, () => {
        regExp.lastIndex = 0;
        for (let index = 0; index < text.length; ++index)
            shouldBe(regExp.exec(text)?.index, index);
    });
});

for (const [name, loop] of Object.entries({ "for-of": "for (const value of array) {", "element": "for (let i = 0; i < 40; ++i) { const value = array[i];" })) {
    test(name, () => {
        const text = JSON.stringify(Array(40).fill(1));
        race(20000, () => JSON.parse(text), define("array", `${loop} if (value !== 1 && value !== 0.5 && value !== undefined) throw new Error("read an element of another shape"); }`), array => {
            array[0] = 0.5;
            array[1] = undefined;
            array.shift();
        });
    });
}

test("elements-of-each-shape", () => {
    const read = compile(define("array", `
        const values = [array[2]];
        for (let i = -1; i < 4; ++i)
            values.push(array[i]);
        for (const value of array)
            values.push(value);
        return values.map(String).join();`));
    for (const array of [[1, 2, 3], ["a", "b", "c"], [1.5, 2.5, 3.5], [1, , 3], ["a", , "c"], [1.5, , 3.5]].flatMap(array => [array, array.slice()])) {
        const all = `${array.at(0)},${array.at(1)},${array.at(2)}`;
        shouldBe(read(array), `${array.at(2)},undefined,${all},undefined,${all}`);
    }
});

// shift() moves the header of a long array over its first element.
test("elements-that-move", () => {
    const text = JSON.stringify(Array(400).fill(1));
    race(500, () => JSON.parse(text), define("array", `
        for (let i = 0; i < 20; ++i) {
            const [first] = array;
            if (first !== 1 || array[0] !== 1 || array[400] !== undefined)
                throw new Error("read through a butterfly that has moved");
        }`), array => {
        for (let i = 0; i < 200; ++i)
            array.shift();
    });
});

test("for-of-restricted", () => {
    const func = compile(define("iterable, array", `let sum = 0; for (const value of iterable) { Thread.restrict(array); sum += value; } return sum;`));
    for (const iterableOf of [array => array, array => array.values()]) {
        const array = JSON.parse("[1, 2, 3]");
        shouldBe(func(iterableOf(array), array), 6);
    }

    const array = JSON.parse("[1, 2, 3]");
    const steps = compile(define("array, restrict", `for (const value of array) restrict(value);`));
    shouldThrow(() => steps(array, value => {
        shouldBe(value, 1);
        new Thread(() => { Thread.restrict(array); }).join();
    }), ConcurrentAccessError);
});
