//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// These setters add a property if there is none. Their functions call them without the lock of the receiver.
for (const key of ["constructor", Symbol.toStringTag]) {
    const { set } = Object.getOwnPropertyDescriptor(Iterator.prototype, key);
    for (const receiverFor of [o => o, o => new Proxy(o, { })]) {
        const unraced = { };
        set.call(receiverFor(unraced), 2);
        shouldBe(unraced[key], 2);

        const objects = Array.from({ length: 300 }, () => ({ })), receivers = objects.map(receiverFor), gate = { arrived: 0 };
        inParallel(2, defines => objects.forEach((object, i) => {
            Atomics.add(gate, "arrived", 1);
            for (let spins = 0; spins < 500 && Atomics.load(gate, "arrived") < 2 * i + 2; ++spins) { }
            for (let delay = i % (defines ? 7 : 11); delay--;)
                Atomics.load(gate, "arrived");
            if (defines)
                return Object.defineProperty(object, key, { value: 1, writable: false, configurable: true });
            try {
                set.call(receivers[i], 2);
            } catch (error) {
                assert(/readonly property|'set' trap returned falsy/.test(error.message), error.message);
            }
        }));
        shouldBe(objects.filter(object => object[key] !== 1).length, 0);
    }
}
