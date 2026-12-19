//@ skip if $memoryLimited or $addressBits <= 32
// The length doesn't fit in an int32.

function sumOfFirst(array, count) {
    let sum = 0;
    for (const value of array) {
        sum += value;
        if (!--count)
            break;
    }
    return sum;
}
noInline(sumOfFirst);

function test(array, expected) {
    for (let i = 0; i < testLoopCount; ++i) {
        const actual = sumOfFirst(array, 8);
        if (actual !== expected)
            throw new Error(`bad value: ${actual} (expected ${expected})`);
    }
}

test(new Uint8Array([1, 2, 3, 4, 5, 6, 7, 8]), 36);
const large = new Uint8Array(2 ** 31 + 16);
large.set([2, 3, 4, 5, 6, 7, 8, 9]);
test(large, 44);
test(new Uint8Array([1, 2, 3, 4, 5, 6, 7, 8]), 36);

const iterator = large.keys();
if (iterator.next().value !== 0)
    throw new Error("bad first key");
if (large.at(-1) !== 0 || large.at(2 ** 31 + 16) !== undefined)
    throw new Error("bad at()");
