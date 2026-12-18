//@ runDefault

let seed = 1;
function random() {
    seed = (Math.imul(seed, 1664525) + 1013904223) | 0;
    return seed;
}

function compare(a, b) {
    if (a !== a || b !== b)
        return (a !== a) - (b !== b);
    if (a === b)
        return Object.is(b, -0) - Object.is(a, -0);
    return a < b ? -1 : 1;
}

function check(constructor, length, generator) {
    const convert = constructor.name.startsWith("Big") ? value => BigInt(value | 0) : value => value;
    const array = new constructor(length).map((_, index) => convert(generator(index)));
    const expected = array.toSorted(length <= 1000 ? compare : undefined);
    for (const actual of [array.toSorted(), array.sort()]) {
        const index = actual.findIndex((value, index) => !Object.is(value, expected[index]));
        if (index !== -1)
            throw new Error(`${constructor.name}(${length}), ${generator}: got ${actual[index]} at ${index}, expected ${expected[index]}`);
    }
}

const specialValues = [NaN, -Infinity, -1, -0, 0, 1, Infinity];
const special = () => specialValues[(random() >>> 16) % specialValues.length];

for (const constructor of [Int8Array, Uint8Array, Uint8ClampedArray, Int16Array, Uint16Array, Int32Array, Uint32Array, Float16Array, Float32Array, Float64Array, BigInt64Array, BigUint64Array]) {
    for (const length of [0, 1, 2, 3, 4, 5, 15, 16, 17, 64, 65, 1000]) {
        for (const generator of [() => random() >> 16, special, index => index, index => -index])
            check(constructor, length, generator);
    }
}

check(Float64Array, (1 << 17) + 1, index => !(index % 4096) ? 0 : index & 1 ? random() : special());

for (const constructor of [Float16Array, Float32Array, Float64Array]) {
    for (const length of [4, 5, (1 << 20) / constructor.BYTES_PER_ELEMENT + 1]) {
        const array = new constructor(length);
        array.set([1, -1], 2);
        new Uint8Array(array.buffer, constructor.BYTES_PER_ELEMENT, constructor.BYTES_PER_ELEMENT).fill(0xff);
        array.sort();
        const ends = [array[0], array[1], array.at(-2), array.at(-1)].join();
        if (ends !== "-1,0,1,NaN")
            throw new Error(`${constructor.name}(${length}) with a negative NaN: got ${ends}`);
    }
}
