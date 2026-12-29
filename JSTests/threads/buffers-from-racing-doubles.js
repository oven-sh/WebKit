//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// Each element is converted from one value. The two take different ways through toInt32().
const large = 1e21, small = 7.5, array = Array.from({ length: 8 }, () => small).slice(), state = { hasStarted: false, isDone: false };
const typed = Float64Array.from(array), types = [Int32Array, Uint32Array, Int16Array, Uint8ClampedArray];
inParallel(2, isWriter => {
    while (isWriter && !Atomics.load(state, "isDone")) {
        Atomics.store(state, "hasStarted", true);
        for (let i = 0; i < 1024; ++i)
            array[i & 7] = typed[i & 7] = i & 8 ? large : small;
    }
    while (!Atomics.load(state, "hasStarted")) { }
    try {
        for (const Type of isWriter ? [] : types) {
            const copy = new Type(array.length), [first, second] = Type.of(large, small);
            for (let i = 0; i < Math.max(testLoopCount / 2, 2000); ++i) {
                copy.set(i & 1 ? array : typed);
                assert(copy.every(value => value === first || value === second), "converted from two values");
            }
        }
    } finally {
        Atomics.store(state, "isDone", true);
    }
});
