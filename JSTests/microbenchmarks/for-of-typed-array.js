const array = new Uint32Array(1024);
for (let i = 0; i < array.length; ++i)
    array[i] = i;

function sum(array) {
    let result = 0;
    for (const value of array)
        result += value;
    return result;
}
noInline(sum);

let result = 0;
for (let i = 0; i < 2e4; ++i)
    result += sum(array);

if (result !== 523776 * 2e4)
    throw new Error("bad result: " + result);
