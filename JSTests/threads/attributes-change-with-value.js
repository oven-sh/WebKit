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

for (const [name, test] of Object.entries(findsOldAttributes)) {
    const shared = { object: null, tested: 0, isOver: 0 };
    const readers = Array.from({ length: 2 }, () => new Thread(() => {
        let wrong = 0;
        let last = null;
        while (!Atomics.load(shared, "isOver")) {
            const { object } = shared;
            if (object === last || object.y !== -1)
                continue;
            last = object;
            Atomics.add(shared, "tested", 1);
            if (test(object))
                wrong++;
        }
        return wrong;
    }));
    for (let i = 0; i < 4000 || Atomics.load(shared, "tested") < 100; i++) {
        // The readers may not have a core yet.
        if (i >= 4000)
            Atomics.wait(shared, "isOver", 0, 1);
        const object = { x: 1, y: 0 };
        shared.object = object;
        for (let spins = i & 31; spins--;)
            Atomics.load(shared, "isOver");
        Object.defineProperty(object, "y", { value: -1, writable: false, enumerable: false, configurable: false });
    }
    Atomics.store(shared, "isOver", 1);
    shouldBe(`${name}: ${readers.map(reader => reader.join()).join()}`, `${name}: 0,0`);
}
