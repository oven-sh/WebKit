//@ requireOptions("--useJSThreads=1")
load("./resources/reshaping.js", "caller relative");

let descriptor = { value: 1 }, descriptors = { x: descriptor };
race(120, round => {
    descriptor = round & 1 ? { value: 1 } : Object.getOwnPropertyDescriptor({ x: 1 }, "x");
    descriptors = { x: descriptor };
    delete descriptor.writable;
    reshape(descriptor, round >> 1);
    for (const key of reshapingKeys)
        descriptors[key] = descriptor;
    for (const key of reshapingKeys)
        delete descriptors[key];
}, () => {
    shouldBe(Object.defineProperty({}, "x", descriptor).x, 1);
    const object = {};
    try {
        Object.defineProperties(object, descriptors);
    } catch (error) {
        // Seeing that a property is there and getting it are two steps.
        assert(error instanceof TypeError);
        return;
    }
    for (const key of Reflect.ownKeys(object))
        shouldBe(object[key], 1);
});

// The functions for a native accessor are made once.
const functions = inParallel(4, () => Object.values(Object.getOwnPropertyDescriptors(RegExp)).flatMap(d => [d.get, d.set]));
for (const list of functions)
    list.forEach((f, i) => shouldBe(f, functions[0][i]));

const symbol = Symbol(), withSymbol = { [symbol]: 1 };
inParallel(4, () => shouldBe(Object.getOwnPropertySymbols(withSymbol)[0], symbol));
