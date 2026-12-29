//@ requireOptions("--useJSThreads=1", "--usePlainStoresWithThreads=1")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// A property that optimized code overwrites without a lock stays as it is once it is read-only, and loses no store to a definition.
let serial = 0;
function whileOverwriting(change) {
    const name = "count" + serial++;
    const object = { [name]: 0, other: 0 }, control = { isWarm: 0, stop: false };
    const overwrite = new Function("object", "turns", `
        for (let i = 0; i < turns; ++i)
            object.${name}++;
        return currentTier();`);
    noInline(overwrite);
    const writer = new Thread(() => {
        let turns = 0;
        try {
            shouldReachTier("overwriting", () => overwrite({ [name]: 0, other: 0 }, 20));
        } finally {
            Atomics.store(control, "isWarm", 1);
        }
        do {
            overwrite(object, 5000);
            turns += 5000;
        } while (!control.stop);
        return turns;
    });
    while (!Atomics.load(control, "isWarm")) { }
    sleepSeconds(0.001);
    change(object, name);
    const afterChange = object[name];
    control.stop = true;
    return { turns: writer.join(), afterChange, atEnd: object[name] };
}
for (let i = 0; i < 5; ++i) {
    for (const change of [object => Object.freeze(object), (object, name) => Object.defineProperty(object, name, { writable: false })]) {
        const { afterChange, atEnd } = whileOverwriting(change);
        shouldBe(atEnd, afterChange);
    }
    const { turns, atEnd } = whileOverwriting((object, name) => Object.defineProperty(object, name, { enumerable: false }));
    shouldBe(atEnd, turns);
}

// The order of the keys and the values outlast any number of retired slots.
for (const flattens of [false, true]) {
    const object = { a: 1, b: 2, c: 3 };
    for (let i = 0; i < 1500; ++i) {
        object["k" + i] = i;
        Object.defineProperty(object, "b", i % 2 ? { value: i } : { get: () => i });
        if (flattens)
            $vm.flattenDictionaryObject(object);
        shouldBe(JSON.stringify(object), `{"a":1,"b":${i},"c":3,"k${i}":${i}}`);
        delete object["k" + i];
    }
}

// A retired slot lets go of its value, also beside a thread that only allocates.
{
    const control = { stop: false };
    const busy = new Thread(() => {
        while (!control.stop)
            control.garbage = [{ }];
    });
    const holders = [], references = [];
    for (let i = 0; i < 200; ++i) {
        const holder = { a: 1, value: { } };
        references.push(new WeakRef(holder.value));
        if (i % 2)
            delete holder.value;
        else
            Object.defineProperty(holder, "value", { get: Math.random });
        holders.push(holder, { ...holder });
    }
    let alive = references.length;
    for (let i = 0; i < 100 && alive > 10; ++i) {
        releaseWeakRefs();
        fullGC();
        alive = references.filter(reference => reference.deref()).length;
    }
    control.stop = true;
    busy.join();
    assert(alive <= 10, `${alive} values of ${holders.length / 2} objects are alive`);
}

// The slot of a deleted property is cleared later, and no other property has moved into it by then.
new Thread(() => {
    const object = { first: { }, second: { }, third: 3 };
    for (let i = 0; i < 20; ++i)
        object["key" + i] = [i];
    delete object.first;
    $vm.toUncacheableDictionary(object);
    delete object.second;
    delete object.key19;
    $vm.flattenDictionaryObject(object);
    Object.assign(object, { second: [2], fourth: [4], key19: [19] });
    const before = JSON.stringify(object);
    for (let i = 0; i < 3; ++i)
        fullGC();
    shouldBe(JSON.stringify(object), before);
}).join();
