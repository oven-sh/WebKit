//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// Sorting stays in bounds while another thread changes the elements.
for (const [Type, length] of [[Uint8Array, 300], [Int16Array, 100], [Int16Array, 300], [Float32Array, 600], [Float64Array, 300]]) {
    const whole = new Type(length + 64).fill(127);
    const array = whole.subarray(32, 32 + length).fill(0);
    const state = { done: false };
    inParallel(2, thread => {
        for (let i = 0; thread ? !Atomics.load(state, "done") : i < 300; ++i) {
            if (thread)
                array.fill(i % 101, i * 7 % length, i * 7 % length + 9);
            else
                array.sort();
        }
        Atomics.store(state, "done", true);
    });
    whole.forEach((value, i) => shouldBe(value === 127, i < 32 || i >= 32 + length));
}

// Copying from an array that changes its length and its shape.
const state = { source: [1], done: false };
inParallel(3, thread => {
    for (let i = 0; thread ? !Atomics.load(state, "done") : i < 2000; ++i) {
        if (!thread) {
            const source = state.source = new Array(20).fill(1);
            source.push(1.5);
            source.length = 3;
            source.push("1");
            source.shift();
            continue;
        }
        const target = new Float64Array(32).fill(1);
        target.set(state.source);
        for (const copy of [target, new Float64Array(state.source), Float64Array.from(state.source)])
            assert(copy.every(value => value === 1 || value === 1.5 || value !== value), String(copy));
    }
    Atomics.store(state, "done", true);
});

// Neighbouring elements are separate locations.
const bytes = new Uint8Array(4);
inParallel(4, thread => {
    for (let i = 0; i < 20000; ++i)
        ++bytes[thread];
});
shouldBe(bytes.join(), "32,32,32,32");

const growable = new SharedArrayBuffer(4, { maxByteLength: 1 << 20 });
const tracking = new Int32Array(growable);
inParallel(4, () => {
    for (let i = 0; i < 200; ++i) {
        try {
            growable.grow(growable.byteLength + 1024);
        } catch (error) {
            assert(error instanceof RangeError, String(error));
        }
        Atomics.add(tracking, tracking.length - 1, 1);
    }
});
let sum = 0;
for (let i = 0; i < tracking.length; i += 256)
    sum += tracking[i];
shouldBe(sum, 800);
