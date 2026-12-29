//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");
load("./resources/optimized.js", "caller relative");

// for-in and the lists of keys, beside a thread that deletes properties and reuses their places.
{
    const names = Array.from({ length: 12 }, (_, i) => "p" + i);
    const make = () => {
        const object = { };
        for (const name of names)
            object[name] = name;
        return object;
    };
    const box = { object: make() };
    const read = () => {
        const { object } = box;
        for (const name in object) {
            const value = object[name];
            assert(value === name || value === undefined);
            assert(name !== "p0" || (name in object && object.hasOwnProperty(name)));
        }
        shouldBe(Object.keys(object)[0], "p0");
        assert(Object.hasOwn(object, "p0") && !Object.hasOwn(object, "none"));
        shouldBe(Object.assign({ }, object).p0, "p0");
        return currentTier() >= requiredTier;
    };
    const write = () => {
        const { object } = box;
        for (const name in object)
            object[name] = name;
        return currentTier() >= requiredTier;
    };
    raceOptimized(10000, read, read, write, i => {
        const { object } = box;
        delete object[names[1 + i % 11]];
        object.other = "other";
        box.object = make();
        return currentTier() >= requiredTier;
    });
}

// What hasOwnProperty() remembers is about the structure that it has looked at.
{
    const box = { object: { }, name: "" };
    const ask = () => {
        const { object, name } = box;
        object.hasOwnProperty(name);
        assert(!object.hasOwnProperty(name) === !(name in object) || object.hasOwnProperty(name));
        return currentTier() >= requiredTier;
    };
    raceOptimized(20000, ask, ask, i => {
        const object = { }, name = "n" + (i & 4095);
        box.name = name;
        box.object = object;
        object[name] = 1;
        return currentTier() >= requiredTier;
    });
}

// for-in over elements that come and go.
{
    const array = [0, 1, 2];
    const read = () => {
        for (const index in array) {
            const value = array[index];
            assert(value === +index || (value === undefined && index > 2));
        }
        return currentTier() >= requiredTier;
    };
    raceOptimized(3000, read, read, i => {
        if (i & 15)
            array.push(array.length);
        else
            array.length = 3;
        return currentTier() >= requiredTier;
    });
}

{
    const restricted = new Thread(() => Thread.restrict({ a: 1 })).join();
    for (const use of ["for (const name in object);", "Object.keys(object)", "Object.hasOwn(object, 'a')", "Object.assign({ }, object)", "Object.getPrototypeOf(object)", "Object.prototype.toString.call(object)"]) {
        const access = new Function("object", `globalThis.sink = (() => { ${use.startsWith("for") ? "" : "return"} ${use} })(); return currentTier() >= requiredTier;`);
        noInline(access);
        raceOptimized(10, () => access({ a: 1 }));
        shouldThrow(() => access(restricted), ConcurrentAccessError);
    }
}

// The fields of a Date are those of its time.
{
    const date = new Date(Date.UTC(2000, 0));
    const read = () => {
        const year = date.getUTCFullYear();
        assert(year === 2000 || year === 2001);
        return currentTier() >= requiredTier;
    };
    raceOptimized(20000, read, read, i => {
        date.setTime(Date.UTC(2000 + (i & 1), 0));
        shouldBe(date.getUTCFullYear(), 2000 + (i & 1));
        return currentTier() >= requiredTier;
    });
}

// Threads that shared the state of Math.random() would repeat each other's numbers.
{
    const drawn = [0, 1, 2].map(() => new Float64Array(1 << 14));
    const draw = (i, thread) => {
        for (let j = 0; j < 64; ++j)
            drawn[thread][(i * 64 + j) % (1 << 14)] = Math.random();
        return currentTier() >= requiredTier;
    };
    raceOptimized(2000, draw, draw, draw);
    const all = drawn.flatMap(numbers => [...numbers]).filter(Boolean);
    assert(all.length >= 3 * 64 && new Set(all).size >= all.length - 1);
}

{
    function add(a, b) { return this.base + a + b; }
    const box = { bound: add.bind({ base: 1 }, 2), proxy: new Proxy({ a: 1 }, { }) };
    runOptimized(i => {
        shouldBe(box.bound(i), i + 3);
        shouldBe(box.bound.length, 1);
        shouldBe(box.proxy.a, 1);
        box.bound = add.bind({ base: 1 }, 2);
        box.proxy = new Proxy(Object.create(null), { get: () => 1 });
        assert(add.toString().startsWith("function add"));
        return currentTier() >= requiredTier;
    });
}

// A proxy whose traps come and go, and one that is revoked or restricted.
{
    const target = { a: 1, 0: 1 }, handler = { }, proxy = new Proxy(target, handler);
    const traps = { get: () => 2, has: () => true, set: () => true };
    const restricted = new Thread(() => Thread.restrict(new Proxy(target, traps))).join();
    const revocable = Proxy.revocable(target, traps);
    revocable.revoke();
    for (const use of ["x.a <= 2", "x[key] <= 2", "x[0] <= 2", "'a' in x", "key in x", "x.a = 1", "x[key] = 1", "x[0] = 1"]) {
        const access = new Function("x", "key", `"use strict"; assert(${use}); return currentTier() >= requiredTier;`);
        noInline(access);
        raceOptimized(2000, () => access(proxy, "a"), () => access(proxy, "a"), i => {
            const name = Object.keys(traps)[i % 3];
            return i & 1 ? delete handler[name] : !!(handler[name] = traps[name]);
        });
        shouldThrow(() => access(restricted, "a"), ConcurrentAccessError);
        shouldThrow(() => access(revocable.proxy, "a"), TypeError);
    }
}

// Threads of one VM run the same optimized code, and only one of them may call into the instance.
if (typeof WebAssembly !== "undefined") {
    const module = new WebAssembly.Module(Uint8Array.fromHex("0061736d0100000001070160027f7f017f030201000707010361646400000a09010700200020016a0b"));
    const makeCaller = () => {
        const call = new Function("add", `return () => { assert(add(1, 2) === 3); return currentTier(); } // ${Math.random()}`)(new WebAssembly.Instance(module).exports.add);
        noInline(call);
        shouldReachTier("a call into WebAssembly", call);
        inParallel(8, () => {
            for (let i = 0; i < 100; ++i)
                shouldThrow(call, ConcurrentAccessError);
        });
        call();
    };
    makeCaller();
    new Thread(makeCaller).join();
}

// The integer keys are a snapshot, also of an object whose holes machine code fills without the lock.
{
    const objects = Array.from({ length: Math.min(testLoopCount, 2000) }, () => {
        const object = { };
        for (let i = 1; i < 100; i += i === 97 ? 2 : 1)
            object[i] = i;
        return object;
    });
    const box = { object: objects[0], fence: 0 };
    const read = i => {
        const object = Atomics.load(box, "object");
        const values = Object.values(i & 1 ? object : Object.assign({ }, object));
        assert(!values.includes(98) || !values[0], "only the later of two keys");
        return currentTier() >= requiredTier;
    };
    const write = i => {
        const object = Atomics.store(box, "object", objects[i % objects.length]);
        for (let turn = 100 + i % 200; turn--;)
            object[1] = 1;
        object[0] = 0;
        Atomics.add(box, "fence", 1);
        object[98] = 98;
        return currentTier() >= requiredTier;
    };
    raceOptimized(2000, write, read, read, read);
}
