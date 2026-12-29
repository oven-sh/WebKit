//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// Object.defineProperty() changes a value and its attributes in one step. So whoever has read the new value finds the new attributes.
const findsOldAttributes = {
    keys: object => Object.keys(object).length === 2,
    entries: object => Object.entries(object).length === 2,
    forIn: object => {
        let count = 0;
        for (const key in object)
            count++;
        return count === 2;
    },
    spread: object => "y" in { ...object },
    assign: object => "y" in Object.assign({ }, object),
    stringify: object => JSON.stringify(object).includes("y"),
    propertyIsEnumerable: object => object.propertyIsEnumerable("y"),
    descriptor: object => Object.getOwnPropertyDescriptor(object, "y").writable,
};
// These would change an object that is still as it was made.
const changes = {
    put: object => Reflect.set(object, "y", -1),
    putInStrictMode: object => {
        "use strict";
        try {
            object.y = -1;
            return true;
        } catch {
            return false;
        }
    },
    compareExchange: object => {
        try {
            Atomics.compareExchange(object, "y", 1, 2);
            return true;
        } catch {
            return false;
        }
    },
    remove: object => Reflect.deleteProperty(object, "y"),
};
const reads = {
    "object.y": object => object.y,
    "Reflect.get()": object => Reflect.get(object, "y"),
    "Atomics.load()": object => Atomics.load(object, "y"),
};

const makeObject = () => ({ x: 1, y: 0 });
const hideAndFix = object => Object.defineProperty(object, "y", { value: -1, writable: false, enumerable: false, configurable: false });

function check(name, read, test, needsNewValue, make = makeObject, change = hideAndFix) {
    const shared = { object: null, tested: 0, isOver: 0 };
    // It looks right behind the read, also while nothing has changed, so that the old answer is in every cache.
    const isWrong = needsNewValue ? object => read(object) === -1 && test(object) : object => {
        const value = read(object);
        return test(object) && value === -1;
    };
    const readers = Array.from({ length: 2 }, () => new Thread(() => {
        let wrong = 0;
        let last = null;
        while (!Atomics.load(shared, "isOver")) {
            const { object } = shared;
            if (!object || object === last)
                continue;
            if (isWrong(object))
                wrong++;
            if (read(object) === -1) {
                last = object;
                Atomics.add(shared, "tested", 1);
            }
        }
        return wrong;
    }));
    for (let i = 0; i < 3000 || Atomics.load(shared, "tested") < 100; i++) {
        // The readers may not have a core yet.
        if (i >= 3000)
            Atomics.wait(shared, "isOver", 0, 1);
        const object = make();
        shared.object = object;
        for (let spins = i & 31; spins--;)
            Atomics.load(shared, "isOver");
        change(object);
    }
    Atomics.store(shared, "isOver", 1);
    shouldBe(`${name}: ${readers.map(reader => reader.join()).join()}`, `${name}: 0,0`);
}

for (const [way, read] of Object.entries(reads)) {
    for (const [name, test] of Object.entries(findsOldAttributes))
        check(`${way}, ${name}`, read, test, false);
}
for (const [name, test] of Object.entries(changes))
    check(name, reads["object.y"], test, true);

// A class field makes the property enumerable again.
{
    const Returns = class {
        constructor(object) { return object; }
    };
    const Defines = class extends Returns {
        y = -1;
    };
    const makeHidden = () => Object.defineProperty({ x: 1, y: 0 }, "y", { enumerable: false });
    for (const [way, read] of Object.entries(reads))
        check(`class field, ${way}`, read, object => Object.keys(object).length === 1, false, makeHidden, object => new Defines(object));
}
