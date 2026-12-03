//@ requireOptions("--useImmutableArrayBuffer=1")
function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error(`bad value: ${actual}, expected ${expected}`);
}
function shouldThrowTypeError(func) {
    try {
        func();
    } catch (error) {
        shouldBe(error instanceof TypeError, true);
        return;
    }
    throw new Error(`did not throw: ${func}`);
}

const buffer = new Uint8Array([1, 2, 3, 4, 5, 6, 7, 8]).buffer.transferToImmutable();
const bytes = new Uint8Array(buffer);
const species = constructor => Object.assign(new constructor(8), { constructor: { [Symbol.species]: function () { return constructor === ArrayBuffer ? buffer : bytes; } } });

shouldBe(buffer.immutable, true);
shouldBe(buffer.slice().immutable, false);
shouldBe(buffer.sliceToImmutable(1, 3).immutable, true);
shouldBe(new Uint8Array(buffer.sliceToImmutable(1, 3)).join(), "2,3");
shouldBe(Reflect.set(bytes, 0, 9), false);
shouldBe(Reflect.defineProperty(bytes, 0, { value: 9 }), false);
shouldBe(Reflect.defineProperty(bytes, 0, { value: 1, writable: false }), true);
shouldBe(JSON.stringify(Object.getOwnPropertyDescriptor(bytes, 0)), `{"value":1,"writable":false,"enumerable":true,"configurable":false}`);
shouldBe(Atomics.load(bytes, 0), 1);
shouldBe(species(Uint8Array).subarray(), bytes);

for (const write of [
    () => { "use strict"; bytes[0] = 9; },
    () => bytes.fill(9),
    () => bytes.set([9]),
    () => bytes.set(new Uint8Array(1)),
    () => bytes.copyWithin(0, 1),
    () => bytes.reverse(),
    () => bytes.sort(),
    () => bytes.setFromHex("ff"),
    () => bytes.setFromBase64("AAAA"),
    () => Array.prototype.fill.call(bytes, 9),
    () => new DataView(buffer).setInt8(0, 9),
    () => Atomics.store(bytes, 0, 9),
    () => Atomics.add(bytes, 0, 9),
    () => Atomics.compareExchange(bytes, 0, 1, 9),
    () => buffer.transfer(),
    () => buffer.transferToFixedLength(),
    () => buffer.transferToImmutable(),
    () => species(ArrayBuffer).slice(),
    () => species(Uint8Array).slice(),
    () => species(Uint8Array).map(x => x),
    () => species(Uint8Array).filter(() => true),
    () => Uint8Array.of.call(function () { return bytes; }, 9),
    () => Uint8Array.from.call(function () { return bytes; }, [9]),
])
    shouldThrowTypeError(write);

function put(array, index) { array[index] = 9; }
function putFloat(array) { array[0] = 0.5; }
function setInt8(view) { view.setInt8(0, 9); }
function store(array) { Atomics.store(array, 0, 9); }
function set(array, source) { array.set(source); }
for (const func of [put, putFloat, setInt8, store, set])
    noInline(func);

const mutable = new Uint8Array(8);
const source = new Uint8Array(8);
const view = new DataView(mutable.buffer);
const floats = new Float64Array(1);
for (let i = 0; i < testLoopCount; ++i) {
    put(mutable, i & 7);
    putFloat(floats);
    setInt8(view);
    store(mutable);
    set(mutable, source);
}
put(bytes, 0);
putFloat(new Float64Array(buffer));
shouldThrowTypeError(() => setInt8(new DataView(buffer)));
shouldThrowTypeError(() => store(bytes));
shouldThrowTypeError(() => set(bytes, source));

for (const constructor of [Int8Array, Uint8Array, Uint8ClampedArray, Int16Array, Uint16Array, Int32Array, Uint32Array, Float16Array, Float32Array, Float64Array, BigInt64Array, BigUint64Array]) {
    for (const value of constructor.name.startsWith("Big") ? [9n] : [9, 0.5, NaN]) {
        const putValue = new Function("array", "value", "array[0] = value;");
        noInline(putValue);
        const [mutable, immutable] = [new constructor(1), new constructor(buffer)];
        for (let i = 0; i < testLoopCount; ++i)
            putValue(i & (i - 1) ? mutable : immutable, value);
        putValue(immutable, value);
    }
}

shouldBe(bytes.join(), "1,2,3,4,5,6,7,8");
