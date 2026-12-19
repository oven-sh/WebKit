function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error(`bad value: ${actual} (expected ${expected})`);
}

function shouldThrowTypeError(func) {
    let error;
    try {
        func();
    } catch (e) {
        error = e;
    }
    if (!(error instanceof TypeError))
        throw new Error(`bad error: ${error}`);
    shouldBe(error.message, "Underlying ArrayBuffer has been detached from the view or out-of-bounds");
}

function noop() { }

const constructors = [
    Int8Array, Uint8Array, Uint8ClampedArray, Int16Array, Uint16Array, Int32Array, Uint32Array,
    Float16Array, Float32Array, Float64Array, BigInt64Array, BigUint64Array,
];

// A function for each case has code and exit profiles of its own.
function makeSum() {
    return new Function("array", "callback", `
        let sum = 0;
        let index = 0;
        for (const value of array) {
            sum += Number(value);
            callback(index++);
        }
        return sum;
    `);
}

function fill(array) {
    for (let i = 0; i < array.length; ++i)
        array[i] = typeof array[0] === "bigint" ? BigInt(i) : i;
    return array;
}

for (const constructor of constructors) {
    const sum = makeSum();
    noInline(sum);
    const array = fill(new constructor(16));
    const empty = new constructor(0);
    for (let i = 0; i < testLoopCount / 10; ++i) {
        shouldBe(sum(array, noop), 120);
        if (!(i % 64))
            shouldBe(sum(empty, noop), 0);
    }

    // The buffer is detached while compiled code iterates over the array.
    const detached = fill(new constructor(new ArrayBuffer(16 * constructor.BYTES_PER_ELEMENT)));
    let steps = 0;
    shouldThrowTypeError(() => sum(detached, index => {
        ++steps;
        if (index === 7)
            detached.buffer.transfer();
    }));
    shouldBe(steps, 8);
    shouldThrowTypeError(() => sum(detached, noop));
    for (let i = 0; i < testLoopCount / 10; ++i)
        shouldBe(sum(array, noop), 120);
}

// One function sees every type.
{
    const sum = makeSum();
    noInline(sum);
    const arrays = constructors.map(constructor => fill(new constructor(16)));
    for (let i = 0; i < testLoopCount / 10; ++i)
        shouldBe(sum(arrays[i % arrays.length], noop), 120);
}

// An array over a resizable buffer goes out of bounds, comes back and follows the length of its buffer.
{
    const sum = makeSum();
    noInline(sum);
    const array = fill(new Uint32Array(16));
    for (let i = 0; i < testLoopCount / 10; ++i)
        shouldBe(sum(array, noop), 120);

    const buffer = new ArrayBuffer(64, { maxByteLength: 128 });
    const fixed = fill(new Uint32Array(buffer, 0, 16));
    const tracking = new Uint32Array(buffer);
    for (let i = 0; i < testLoopCount / 10; ++i) {
        shouldBe(sum(fixed, noop), 120);
        shouldBe(sum(tracking, noop), 120);
    }
    buffer.resize(32);
    for (let i = 0; i < testLoopCount / 100; ++i) {
        shouldThrowTypeError(() => sum(fixed, noop));
        shouldBe(sum(tracking, noop), 28);
    }
    buffer.resize(64);
    shouldBe(sum(fixed, noop), 28);
    let steps = 0;
    shouldThrowTypeError(() => sum(fixed, index => {
        ++steps;
        if (index === 3)
            buffer.resize(16);
    }));
    shouldBe(steps, 4);
    steps = 0;
    shouldBe(sum(tracking, index => {
        ++steps;
        if (index === 1)
            buffer.resize(128);
    }), 6);
    shouldBe(steps, 32);
}

// next() of a finished iterator doesn't look at the array. One that is not finished does.
{
    function next(iterator) {
        return iterator.next();
    }
    noInline(next);
    for (let i = 0; i < testLoopCount; ++i) {
        const iterator = new Uint8Array(1).values();
        shouldBe(next(iterator).done, false);
        shouldBe(next(iterator).done, true);
    }

    const array = new Uint8Array(new ArrayBuffer(1));
    const finished = array.values();
    next(finished);
    next(finished);
    const atTheEnd = array.keys();
    next(atTheEnd);
    const started = array.entries();
    array.buffer.transfer();
    shouldBe(next(finished).done, true);
    shouldThrowTypeError(() => next(atTheEnd));
    shouldThrowTypeError(() => next(started));
}
