//@ slow!
//@ runDefault

// More boxes than there is room for, with no allocation of a cell in between.

const count = 70e6;
const array = [null, null];
for (let i = 0; i < count; ++i)
    array[1] = i + 0.5;
if (array[1] !== count - 0.5)
    throw new Error(`bad value: ${array[1]}`);
