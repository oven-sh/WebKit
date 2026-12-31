//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/hot-races.js", "caller relative");

const objects = lines`
    { a: 1, b: 2, count: 0 }
    Object.assign([7, 8], { a: 1, b: 2, count: 0 })
    Object.assign(function () { }, { a: 1, b: 2, count: 0 })
    Object.assign({ }, { c: 3, d: 4, e: 5, f: 6, g: 7, h: 8 }, { a: 1, b: 2, count: 0 })
    new (class { a = 1; b = 2; count = 0; })
    Object.getPrototypeOf(Object.create({ a: 1, b: 2, count: 0 }))
    $vm.toCacheableDictionary({ a: 1, b: 2, count: 0 })`;

const increments = lines`
    x.count++ - n
    x[n & 1 ? "a" : "b"]++ - (n >> 1) + (n & 1)
    Atomics.add(x, "count", 1) - n
    n & 1 ? x.mine === n && delete x.mine : (x.mine = n + 1) > 0`;

raceHotCode({
    own: {
        subjects: objects,
        reads: lines`
            x.a
            x.a | 0
            x[String.fromCharCode(97)]
            "a" in x
            x.hasOwnProperty("a")
            ({ ...x }).a
            Object.assign({ }, x).a`,
        changes: lines`
            x.a = 3; x.a = 4.5; x.a = "five"
            for (const i of Array(40).keys()) x["p" + i] = 9; x.a = 3
            for (const i of Array(40).keys()) x[i] = 9; x.a = 3
            delete x.a
            delete x.a; x.other = 9; x.a = 3
            delete x.b; x.other = 9; Atomics.store(x, "a", 3)
            Object.defineProperty(x, "a", { get: () => 3 })
            Object.defineProperty(x, "a", { value: 3, writable: false }); Object.defineProperty(x, "a", { value: 4 })
            Object.assign(x, { a: 3 }); Object.freeze(x)`,
    },
    // Only its slot refers to the value.
    collected: {
        subjects: objects.map(object => `Object.assign(${object}, { a: { value: [1] } })`),
        reads: lines`
            x.a?.value[0]
            (a => (new Array(50).fill(a), a?.value[0]))(x.a)`,
        changes: lines`
            delete x.a; edenGC(); x.other = { value: [9] }; fullGC()
            Object.defineProperty(x, "a", { get: () => ({ value: [2] }) }); fullGC(); x.other = { value: [9] }; Object.defineProperty(x, "a", { value: { value: [3] } }); edenGC()`,
    },
    absent: {
        subjects: objects,
        reads: lines`
            x.z
            "z" in x
            Object.hasOwn(x, "z")
            Object.keys(x).length
            Reflect.ownKeys(x).length
            Object.isExtensible(x)`,
        changes: lines`
            x.z = 1; x.z = 2; Object.preventExtensions(x)
            Object.setPrototypeOf(x, { z: 1 })
            Object.defineProperty(x, "z", { get: () => 1, enumerable: true })`,
    },
    accessor: {
        subjects: lines`
            { get a() { return 1; }, b: 2 }
            Object.defineProperty([], "a", { get: () => 1, configurable: true })`,
        reads: lines`
            x.a
            x[String.fromCharCode(97)]`,
        changes: lines`
            Object.defineProperty(x, "a", { get: () => 2 })
            Object.defineProperty(x, "a", { value: 0x41414141 })
            Object.defineProperty(x, "a", { get: undefined })
            Object.defineProperty(x, "a", { get() { throw new RangeError; } })
            delete x.a; x.other = 0x41414141
            for (const i of Array(200).keys()) x["p" + i] = 9; delete x.a; x.other = 0x41414141`,
    },
    stores: {
        subjects: objects,
        reads: increments,
        changes: lines`
            for (const i of Array(200).keys()) x["p" + i] = 9
            for (const i of Array(2000).keys()) x[i] = 9
            for (const i of Array(30).keys()) if (x.theirs = -i, x.theirs !== -i || !delete x.theirs) throw new Error("a write was lost")
            Object.create(x).count; Object.setPrototypeOf(x, null)`,
    },
    // Named properties move with the header of the elements.
    storesToArrays: {
        subjects: [2, 500].map(length => `Object.assign(Array(${length}).fill(7), { a: 1, b: 2, count: 0 })`),
        reads: increments,
        changes: lines`
            for (const i of Array(100).keys()) x.unshift(9)
            ensureArrayStorage(x); for (const i of Array(100).keys()) i & 2 ? x.shift() : x.unshift(9)`,
    },
    storeAfterMiss: {
        subjects: objects,
        reads: ["(x.a ??= 5) === 5 ? x.a : 5"],
        changes: ["delete x.a"],
    },
    freeze: {
        subjects: objects.map(object => `Object.assign(${object}, [7])`),
        reads: lines`
            x.a = n, 0
            x[0] = n, 0`,
        changes: ["for (const sum of [Object.freeze(x).a + x[0]]) if (sleepSeconds(1e-4), x.a + x[0] !== sum) throw new Error('stored after freeze()')"],
    },
    // What one access has found out about the structure says nothing at the next.
    twoSites: {
        script: `const first = object => object.a + object[0], second = object => object.b + object[1];
            const before = () => Object.assign([1, 2], { a: 10, b: 20 }), third = Object.assign([1, 2, null], { c: 9, b: 20, a: 10 });
            const reshape = object => Object.assign(object, { c: 9, d: 9, e: 9, 2: 0.5 })`,
        rehearse: "first(before()); first(third); second(reshape(before())); second(third)",
        subjects: ["before()"],
        reads: lines`
            first(x) + second(x)
            first(x) + ("c" in x ? second(x) : 22)
            first(x) + (Object.getPrototypeOf(x) === Array.prototype)`,
        changes: ["reshape(x)", "reshape(x); x[2] = null"],
    },
    // The store must not land in a slot that has been given another use.
    storesToChangedProperty: {
        subjects: objects,
        reads: lines`
            x.a = 1, x.a = 1, x.other
            x[String.fromCharCode(97)] = 1, x.other`,
        changes: lines`
            delete x.a; x.other = 9
            Object.defineProperty(x, "a", { get: () => 3, set() { } }); x.other = x.a
            Object.defineProperty(x, "a", { value: 3, writable: false }); sleepSeconds(1e-4); x.other = x.a`,
    },
    privateNames: {
        script: `class Stamp extends function (x) { return x; } {
            #a = 1;
            #count = 0;
            #method() { return this.#a; }
            static get(x) { return x.#a; }
            static set(x, value) { x.#a = value; }
            static call(x) { return x.#method(); }
            static increment(x) { return x.#count++; }
        }
        class Late extends function (x) { return x; } {
            #a = 1;
            #method() { }
            static hasField(x) { return #a in x; }
            static hasBrand(x) { return #method in x; }
        }`,
        subjects: objects.map(object => `new Stamp(${object})`),
        reads: lines`
            Stamp.get(x)
            Stamp.call(x)
            Stamp.increment(x) - n
            Late.hasField(x)
            Late.hasBrand(x)`,
        changes: lines`
            Stamp.set(x, 2); new Late(x)
            for (const i of Array(200).keys()) x["p" + i] = 9; Stamp.set(x, "two")`,
    },
    restricted: {
        subjects: lines`
            { a: 1, 0: 1 }
            Object.assign([1], { a: 1 })`,
        reads: lines`
            x.a
            x[0]
            x.a = 1
            Array.isArray(x) && [...x][0]`,
        changes: ["new Thread(() => Thread.restrict(x)).join()"],
    },
});
