function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error(`bad value: ${actual} (expected ${expected})`);
}

const outOfBoundsMessage = "Underlying ArrayBuffer has been detached from the view or out-of-bounds";
const notTypedArrayMessage = "Receiver should be a typed array view";

function shouldThrowTypeError(func, message) {
    let error;
    try {
        func();
    } catch (e) {
        error = e;
    }
    if (!(error instanceof TypeError))
        throw new Error(`bad error: ${error}`);
    shouldBe(error.message, message);
}

function noop() { }

const constructors = [
    Int8Array, Uint8Array, Uint8ClampedArray, Int16Array, Uint16Array, Int32Array, Uint32Array,
    Float16Array, Float32Array, Float64Array, BigInt64Array, BigUint64Array,
];

// Each function gets code of its own. Functions with the same source share it, so the source has a number in it.
let functionCount = 0;
function makeFunction(...args) {
    const body = args.pop();
    const func = new Function(...args, `/* ${functionCount++} */ ${body}`);
    noInline(func);
    return func;
}

function makeSum() {
    return makeFunction("array", "callback", `
        let sum = 0;
        let index = 0;
        for (const value of array) {
            sum += Number(value);
            callback(index++);
        }
        return sum;
    `);
}

function makeNext() {
    return makeFunction("iterator", "return iterator.next();");
}

function makeAt() {
    return makeFunction("array", "index", "return Uint8Array.prototype.at.call(array, index);");
}

function fill(array) {
    for (let i = 0; i < array.length; ++i)
        array[i] = typeof array[0] === "bigint" ? BigInt(i) : i;
    return array;
}

// The builtins that read the length have one exit profile for all of their callers. After the first exit there, what is compiled
// calls the C++ function instead. So all functions are compiled here, before the first case that makes one of them exit.

const sums = constructors.map(constructor => {
    const sum = makeSum();
    const array = fill(new constructor(16));
    const empty = new constructor(0);
    for (let i = 0; i < testLoopCount / 10; ++i) {
        shouldBe(sum(array, noop), 120);
        if (!(i % 64))
            shouldBe(sum(empty, noop), 0);
    }
    return { constructor, sum, array };
});

// One function sees every type.
const sumOfEveryType = makeSum();
function testEveryType() {
    for (let i = 0; i < testLoopCount / 10; ++i)
        shouldBe(sumOfEveryType(sums[i % sums.length].array, noop), 120);
}
testEveryType();

const uint32Array = fill(new Uint32Array(16));
function compiledSum() {
    const sum = makeSum();
    for (let i = 0; i < testLoopCount / 10; ++i)
        shouldBe(sum(uint32Array, noop), 120);
    return sum;
}
const sumOfFixed = compiledSum();
const sumOfTracking = compiledSum();
const sumOfShrinking = compiledSum();
const sumOfGrowing = compiledSum();

function compiledNext() {
    const next = makeNext();
    for (let i = 0; i < testLoopCount / 2; ++i) {
        const iterator = new Uint8Array(1).values();
        shouldBe(next(iterator).done, false);
        shouldBe(next(iterator).done, true);
    }
    return next;
}
const nextOfFinished = compiledNext();
const nextOfUnfinished = compiledNext();

function compiledAt() {
    const at = makeAt();
    for (let i = 0; i < testLoopCount / 2; ++i) {
        shouldBe(at(uint32Array, i % 16), i % 16);
        shouldBe(at(uint32Array, -1), 15);
        shouldBe(at(uint32Array, 16), undefined);
    }
    return at;
}
const atOfDetached = compiledAt();
const atOfResizable = compiledAt();
const atOfOthers = compiledAt();

// The buffer is detached while compiled code iterates over the array.
for (const { constructor, sum } of [...sums, { constructor: Uint32Array, sum: sumOfEveryType }]) {
    const detached = fill(new constructor(new ArrayBuffer(16 * constructor.BYTES_PER_ELEMENT)));
    let steps = 0;
    shouldThrowTypeError(() => sum(detached, index => {
        ++steps;
        if (index === 7)
            detached.buffer.transfer();
    }), outOfBoundsMessage);
    shouldBe(steps, 8);
    shouldThrowTypeError(() => sum(detached, noop), outOfBoundsMessage);
}

// An array over a resizable buffer goes out of bounds, comes back and follows the length of its buffer.
{
    const buffer = new ArrayBuffer(64, { maxByteLength: 128 });
    const fixed = fill(new Uint32Array(buffer, 0, 16));
    const tracking = new Uint32Array(buffer);
    buffer.resize(32);
    shouldThrowTypeError(() => sumOfFixed(fixed, noop), outOfBoundsMessage);
    shouldBe(sumOfTracking(tracking, noop), 28);
    buffer.resize(64);
    shouldBe(sumOfFixed(fixed, noop), 28);
    let steps = 0;
    shouldThrowTypeError(() => sumOfShrinking(fixed, index => {
        ++steps;
        if (index === 3)
            buffer.resize(16);
    }), outOfBoundsMessage);
    shouldBe(steps, 4);
    steps = 0;
    shouldBe(sumOfGrowing(tracking, index => {
        ++steps;
        if (index === 1)
            buffer.resize(128);
    }), 6);
    shouldBe(steps, 32);

    // Compiled again, for resizable arrays too.
    buffer.resize(64);
    fill(tracking);
    for (let i = 0; i < testLoopCount / 10; ++i) {
        shouldBe(sumOfFixed(fixed, noop), 120);
        shouldBe(sumOfTracking(tracking, noop), 120);
    }
    buffer.resize(32);
    for (let i = 0; i < testLoopCount / 100; ++i) {
        shouldThrowTypeError(() => sumOfFixed(fixed, noop), outOfBoundsMessage);
        shouldBe(sumOfTracking(tracking, noop), 28);
    }
}

// next() of a finished iterator doesn't look at the array. One that is not finished does.
{
    const array = new Uint8Array(new ArrayBuffer(1));
    const finished = array.values();
    finished.next();
    finished.next();
    const atTheEnd = array.keys();
    atTheEnd.next();
    const started = array.entries();
    array.buffer.transfer();
    shouldBe(nextOfFinished(finished).done, true);
    shouldThrowTypeError(() => nextOfUnfinished(atTheEnd), outOfBoundsMessage);
    shouldThrowTypeError(() => nextOfUnfinished(started), outOfBoundsMessage);
}

// at() throws for the same arrays, and for what is not a typed array.
{
    const detached = new Uint32Array(new ArrayBuffer(64));
    detached.buffer.transfer();
    shouldThrowTypeError(() => atOfDetached(detached, 0), outOfBoundsMessage);

    const buffer = new ArrayBuffer(64, { maxByteLength: 128 });
    const fixed = fill(new Uint32Array(buffer, 0, 16));
    const tracking = new Uint32Array(buffer);
    shouldBe(atOfResizable(fixed, -1), 15);
    buffer.resize(32);
    shouldThrowTypeError(() => atOfResizable(fixed, 0), outOfBoundsMessage);
    shouldBe(atOfResizable(tracking, -1), 7);

    for (const value of [undefined, 1, "string", { length: 1 }, [1], new DataView(new ArrayBuffer(8))])
        shouldThrowTypeError(() => atOfOthers(value, 0), notTypedArrayMessage);
}

// Compiled again after the exits.
testEveryType();
