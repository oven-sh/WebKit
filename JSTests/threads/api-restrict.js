//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");

class Point {
    #hidden = 1;
    key = 1;
    hidden() { return this.#hidden + this.#method(); }
    #method() { return 1; }
}
const withKey = object => Object.assign(object, { key: 1 });

const kinds = {
    object: () => ({ key: 1 }),
    template: () => ({ key: 1, raw: ["a"] }),
    elements: () => ({ key: 1, 0: 1, 1: 2 }),
    frozen: () => Object.freeze({ key: 1, 0: 1 }),
    dictionary: () => { const object = { key: 1 }; for (let i = 0; i < 200; i++) object["p" + i] = i; delete object.p0; return object; },
    instance: () => new Point,
    literalArray: () => [1, 2, 3],
    doubleArray: () => withKey([1.5, 2.5]),
    stringArray: () => ["b", , "a"],
    emptyArray: () => [],
    frozenArray: () => Object.freeze([1, 2]),
    derivedArray: () => (class extends Array {}).of(1, 2),
    map: () => new Map([[1, 2]]),
    set: () => new Set([1]),
    weakMap: () => new WeakMap,
    weakSet: () => new WeakSet,
    date: () => new Date(0),
    regExp: () => /1/,
    globalRegExp: () => /1/g,
    error: () => withKey(new RangeError("message")),
    arrayBuffer: () => new ArrayBuffer(8),
    dataView: () => new DataView(new ArrayBuffer(8)),
    promise: () => Promise.resolve(1),
    proxy: () => new Proxy({ key: 1 }, { get: (target, key, receiver) => key === "missing" ? 3 : Reflect.get(target, key, receiver) }),
    proxyOfArray: () => new Proxy([1, 2], {}),
};

// Each of these would call a trap if the object were a Proxy.
const operationsOnAll = [
    o => o.key,
    o => o.missing,
    o => o.length,
    o => o[0],
    o => o[100],
    o => o["k" + "ey"],
    o => o[Symbol.iterator],
    o => o.toString,
    o => o.__proto__ === Object.prototype,
    o => { o.key = 2; },
    o => { o.added = 2; },
    o => { o.length = 1; },
    o => { o[0] = 2; },
    o => { o[3] = 2; },
    o => { "use strict"; o.key++; },
    o => "key" in o,
    o => 0 in o,
    o => delete o.key,
    o => delete o[0],
    o => o instanceof Point,
    o => `${o}`,
    o => String.raw(o),
    o => o + 1,
    o => { const keys = []; for (const key in o) keys.push(key, o[key]); return keys; },
    o => { const values = []; for (const value of o) values.push(value); return values; },
    o => { with (o) return typeof key; },
    o => { const [first] = o; return first; },
    o => { const { ...rest } = o; return rest; },
    o => ({ ...o }),
    o => [...o],
    o => Math.max(...o),
    o => Math.max.apply(null, o),
    o => Object.create(o).key,
    o => Object.create(o)[0],
    o => { const child = Object.create(o); child.key = 2; return Object.keys(child); },
    o => { const child = Object.create(o); child[0] = 2; return Object.keys(child); },
    o => { const child = Object.setPrototypeOf([1], o); child[7] = 2; return Object.keys(child); },
    o => { const keys = []; for (const key in Object.create(o)) keys.push(key); return keys; },
    o => new Proxy(o, {}).key,
    o => { new (class extends (function () { return o; }) { field = 1; }); },
    o => Object.keys(o),
    o => Object.values(o),
    o => Object.entries(o),
    o => Object.getOwnPropertyNames(o),
    o => Object.getOwnPropertySymbols(o),
    o => Object.getOwnPropertyDescriptor(o, "key"),
    o => Object.keys(Object.getOwnPropertyDescriptors(o)),
    o => Object.hasOwn(o, "key"),
    o => Object.hasOwn(o, 0),
    o => Object.assign({}, o),
    o => Object.assign({}, { a: 1 }, o),
    o => Object.assign(o, { a: 1 }),
    o => Object.assign(o, { a: 1 }, { b: 1 }),
    o => Object.defineProperty(o, "defined", { value: 1, enumerable: true }),
    o => Object.defineProperty(o, 1, { value: 1, writable: true, enumerable: true, configurable: true }),
    o => Object.defineProperty({}, "defined", o),
    o => Object.defineProperties(o, { defined: { value: 1 } }),
    o => Object.defineProperties({}, o),
    o => Object.fromEntries(o),
    o => Object.fromEntries([o]),
    o => Object.getPrototypeOf(o) === Object.prototype,
    o => Object.setPrototypeOf(o, Point.prototype),
    o => Object.preventExtensions(o),
    o => Object.seal(o),
    o => Object.freeze(o),
    o => Object.isExtensible(o),
    o => Object.isSealed(o),
    o => Object.isFrozen(o),
    o => Object.prototype.toString.call(o),
    o => Object.prototype.isPrototypeOf(o),
    o => Object.prototype.propertyIsEnumerable.call(o, "key"),
    o => Object.prototype.__defineGetter__.call(o, "getter", () => 1),
    o => Reflect.ownKeys(o),
    o => Reflect.get(o, "key"),
    o => Reflect.set({}, "key", 2, o),
    o => Reflect.set({}, 0, 2, o),
    o => JSON.stringify(o),
    o => JSON.stringify({ nested: [o] }),
    o => Array.from(o),
    o => [0].concat(o).length,
    o => new Set(o).size,
    o => new Map(o).size,
    o => new Map([o]).size,
    o => new Set([1]).union(o).size,
    o => "1".replace(o, "2"),
    o => "1".split(o),
    ...["test", "toString", Symbol.match, Symbol.matchAll, Symbol.replace, Symbol.search, Symbol.split]
        .map(name => Function("name", "return o => RegExp.prototype[name].call(o, '1')")(name)),
    o => Object.getOwnPropertyDescriptor(RegExp.prototype, "flags").get.call(o),
    o => Atomics.load(o, "key"),
    o => Atomics.add(o, 0, 1),
    ...["at", "concat", "copyWithin", "fill", "flat", "includes", "indexOf", "join", "lastIndexOf", "pop", "push", "reverse", "shift", "slice", "splice", "toReversed", "toSpliced", "toString", "unshift", "with"]
        .map(name => Function("o", `return Array.prototype.${name}.call(o, 0, 1)`)),
    ...["filter", "find", "map", "reduce", "sort", "toSorted"]
        .map(name => Function("o", `return Array.prototype.${name}.call(o, () => 1)`)),
    o => Array.prototype.values.call(o).next(),
];

// These take only a RegExp, and do to it what would call a trap if they took a Proxy.
const operationsOnRegExps = [
    o => o.exec("1"),
    o => o.test("1"),
    o => RegExp.prototype.exec.call(o, "1"),
    o => Reflect.apply(RegExp.prototype.exec, o, ["1"]),
    o => RegExp.prototype.compile.call(o, "2"),
];

function outcome(operation, object) {
    try {
        return JSON.stringify([operation(object), object, Object.isExtensible(object), Object.isSealed(object), Object.isFrozen(object)]);
    } catch (error) {
        return error.name;
    }
}

function checkKind(kind, create) {
    const operations = kind.toLowerCase().endsWith("regexp") ? [...operationsOnAll, ...operationsOnRegExps] : operationsOnAll;
    const failures = [];
    // Nothing changes for the owner.
    for (const operation of operations) {
        const expected = outcome(operation, create()), actual = outcome(operation, Thread.restrict(create()));
        if (actual !== expected)
            failures.push(`${kind}: ${operation} gave ${actual} instead of ${expected}`);
    }

    // Another thread is refused, even where it has cached how to do the same to such an object.
    const objects = operations.map(() => Thread.restrict(create()));
    new Thread(() => operations.forEach((operation, i) => {
        // Atomics throws a TypeError for every proxy.
        if (kind.startsWith("proxy") && String(operation).includes("Atomics"))
            return;
        for (const object of [create(), create(), create(), objects[i], objects[i]]) {
            let error;
            try {
                operation(object);
            } catch (thrown) {
                error = thrown;
            }
            if (error instanceof ConcurrentAccessError !== (object === objects[i]))
                return failures.push(`${kind}: ${operation} was not refused`);
        }
    })).join();
    const untouched = outcome(() => {}, create());
    operations.forEach((operation, i) => {
        if (outcome(() => {}, objects[i]) !== untouched)
            failures.push(`${kind}: ${operation} changed the object`);
    });
    assert(!failures.length, "\n" + failures.join("\n"));
}
for (const [kind, create] of Object.entries(kinds))
    checkKind(kind, create);

const shouldBeRefused = func => shouldThrow(() => new Thread(func).join(), ConcurrentAccessError);

// It is the same object, which any thread can still pass around. What it refers to is not restricted.
{
    const child = { key: 1 };
    const object = { child };
    shouldBe(Thread.restrict(object), object);
    shouldBe(Thread.restrict(object), object);
    shouldBe(new Thread(() => new Map([[object, typeof object]]).get(object) + child.key).join(), "object1");
    shouldBeRefused(() => Thread.restrict(object));
    fullGC();
    shouldBe(object.child, child);
}

// The owner's methods work, and whatever the owner does, the object stays restricted.
{
    shouldBe(Thread.restrict(new Point).hidden(), 2);
    shouldBe(Thread.restrict(new Date(5)).getTime(), 5);
    shouldBe(Thread.restrict(new Map).set(1, 2).get(1), 2);
    assert(Array.isArray(Thread.restrict([])));
    for (const object of [Thread.restrict({}), Thread.restrict([])]) {
        for (let round = 0; round < 2; round++) {
            for (let i = 0; i < 1000; i++)
                object[i] = object["p" + i] = i;
            Array.prototype.sort.call(object);
            shouldBeRefused(() => object[1]);
            shouldBeRefused(() => object.p1);
            object.length = 0;
        }
        Object.freeze(Object.setPrototypeOf(object, null));
        shouldBeRefused(() => object.p1);
    }
}

// An array can be restricted in the middle of an operation on it.
for (const operation of [
    (array, restrict) => { for (const value of array) restrict(); },
    (array, restrict) => array.sort((a, b) => restrict() + a - b),
    (array, restrict) => array.map(restrict),
    (array, restrict) => JSON.stringify(array, (key, value) => key ? restrict() + value : value),
    (array, restrict) => array.join({ toString: restrict }),
    ...["fill", "copyWithin", "includes", "indexOf", "lastIndexOf", "slice", "splice", "toSpliced"].map(name => (array, restrict) => array[name](1, { valueOf: restrict })),
]) {
    const run = restrict => outcome(array => operation(array, () => (restrict(array), 0)), [3, 1, 2]);
    shouldBe(run(Thread.restrict), run(() => {}));
}

// One thread wins a race for it.
{
    const objects = Array.from({ length: 300 }, (_, i) => i % 2 ? { 0: 1 } : [1]);
    const wins = inParallel(4, () => objects.filter(object => {
        try {
            shouldBe(object[0], 1);
            return Thread.restrict(object)[0];
        } catch (error) {
            assert(error instanceof ConcurrentAccessError, error);
        }
    }).length);
    shouldBe(wins.reduce((a, b) => a + b), 300);
}

// A function can be restricted through a proxy. The traps get what they always got, and it can still be revoked.
{
    function target() { return new.target ?? 1; }
    const handler = { has(object) { return this === handler && object === target; } };
    const { proxy, revoke } = Proxy.revocable(target, handler);
    const uses = [() => proxy() === 1, () => new proxy === proxy, () => "key" in proxy, () => Thread.restrict(proxy) === proxy];
    for (let i = 0; i < 100; i++)
        uses.slice(0, 3).forEach(use => use());
    Thread.restrict(proxy);
    for (const use of uses) {
        assert(use());
        shouldBeRefused(use);
    }
    assert(new Thread(() => "key" in new Proxy(target, handler)).join());
    revoke();
    shouldThrow(() => Thread.restrict(proxy)(), TypeError);
}

// Only the owner can wait for a promise. Any thread can settle it.
asyncTest(async () => {
    const { promise, resolve } = Promise.withResolvers();
    Thread.restrict(promise);
    new Thread(resolve, 1).join();
    for (const wait of [
        async () => await promise,
        async () => promise,
        async () => Promise.prototype.then.call(promise),
        async () => Promise.prototype.catch.call(promise),
        async () => Promise.prototype.finally.call(promise),
        async () => (Promise.resolve(promise), 1),
        async () => (await Promise.all([promise]))[0],
        async () => Promise.race([promise]),
        async () => { for await (const value of [promise]) return value; },
        async () => (await async function* () { yield promise; }().next()).value,
    ]) {
        shouldBe(await wait(), 1);
        await shouldReject(new Thread(wait).asyncJoin(), ConcurrentAccessError);
    }
});

// What could not be enforced is not accepted.
for (const value of [undefined, 1, "string", () => {}, new Uint8Array(1), globalThis, Object.prototype, Array.prototype, new Lock])
    shouldThrow(() => Thread.restrict(value), TypeError);

// The rest restricts objects that already have heirs, after which no array takes a fast path.
assert(!$vm.isHavingABadTime(globalThis));

// What a thread has cached about this very object does not outlast the restriction.
{
    const prototype = { inherited: 1 }, child = Object.create(prototype), array = [1, 2, 3];
    const readers = [() => prototype.inherited, () => child.inherited, () => child.missing, () => array.length, () => array[0]];
    for (let i = 0; i < 100; i++)
        readers.forEach(read => read());
    shouldThrow(() => {
        for (const value of array)
            new Thread(() => { if (value === 1) [array, prototype].forEach(object => Thread.restrict(object)); }).join();
    }, ConcurrentAccessError);
    for (const read of readers) {
        shouldThrow(read, ConcurrentAccessError);
        // This one runs on the native thread that the owner had.
        shouldBeRefused(read);
    }
}

checkKind("prototype", () => Object.getPrototypeOf(Object.create({ key: 1 })));
