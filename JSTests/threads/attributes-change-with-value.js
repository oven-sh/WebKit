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
    const shared = { object: null, isOver: 0 };
    const readers = Array.from({ length: 2 }, () => new Thread(() => {
        let wrong = 0;
        let tested = 0;
        let last = null;
        while (!Atomics.load(shared, "isOver")) {
            const { object } = shared;
            if (object === last || object.y !== -1)
                continue;
            last = object;
            tested++;
            if (test(object))
                wrong++;
        }
        return { wrong, tested };
    }));
    for (let i = 0; i < 4000; i++) {
        const object = { x: 1, y: 0 };
        shared.object = object;
        for (let spins = i & 31; spins--;)
            Atomics.load(shared, "isOver");
        Object.defineProperty(object, "y", { value: -1, writable: false, enumerable: false, configurable: false });
    }
    Atomics.store(shared, "isOver", 1);
    const results = readers.map(reader => reader.join());
    shouldBe(`${name}: ${results.map(({ wrong }) => wrong).join()}`, `${name}: 0,0`);
    assert(results.some(({ tested }) => tested), `${name}: nobody saw a new value`);
}
