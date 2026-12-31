//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// Each element is converted from one value. The two take different ways through toInt32(), and a mix gives zero.
const large = 2 ** 63 + 2 ** 11, small = 7.5, length = 1024, state = { hasStarted: false, isDone: false };
const array = Array.from({ length }, () => small).slice(), buffer = new ArrayBuffer(16 * length), typed = new Float64Array(buffer, 0, length).fill(small);

function copyTo(Type) {
    // One more element makes the source overlap the target, which has loops of its own.
    const target = new Type(buffer, typed.byteLength, length + 1), overlapping = new Float64Array(buffer, 0, length + 1);
    overlapping.constructor = { [Symbol.species]: function () { return target; } };
    const copy = target.subarray(0, length), [first, second] = Type.of(large, small);
    for (const way of [() => target.set(array), () => target.set(typed), () => target.set(overlapping), () => overlapping.slice()]) {
        for (let i = 0; i < Math.max(testLoopCount / 8, 500); ++i) {
            way();
            assert(!copy.includes(0), "converted from two values");
        }
        assert(copy.every(value => value === first || value === second), "converted to another value");
    }
}

inParallel(2, isWriter => {
    while (isWriter && !Atomics.load(state, "isDone")) {
        Atomics.store(state, "hasStarted", true);
        for (let i = 0; i < 2 * length; ++i)
            array[i % length] = typed[i % length] = i < length ? large : small;
    }
    while (!Atomics.load(state, "hasStarted")) { }
    try {
        if (!isWriter)
            [Int32Array, Uint32Array, Int16Array, Uint8ClampedArray].forEach(copyTo);
    } finally {
        Atomics.store(state, "isDone", true);
    }
});
