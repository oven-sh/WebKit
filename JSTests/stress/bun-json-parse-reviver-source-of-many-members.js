let next = 0;
const number = () => `${next++}.0`;
const arrayOf = count => `[${Array.from({ length: count }, number).join()}]`;
const objectOf = count => `{${Array.from({ length: count }, (_, index) => `"k${index}":${number()}`).join()}}`;

function check(text) {
    const count = next;
    let seen = 0;
    JSON.parse(text, (key, value, context) => {
        if (typeof value === "number") {
            if (context.source !== `${value}.0`)
                throw new Error(`bad source at ${key}: ${context.source}, expected: ${value}.0`);
            seen++;
        } else if (Object.hasOwn(context, "source"))
            throw new Error(`unexpected source at ${key}: ${context.source}`);
        return value;
    });
    if (seen !== count)
        throw new Error(`bad number of values: ${seen}, expected: ${count}`);
    next = 0;
}

check(`[${Array.from({ length: 1000 }, () => arrayOf(200)).join()}]`);
check(`[${Array.from({ length: 20000 }, (_, index) => index % 2 ? objectOf(index % 7) : arrayOf(index % 11)).join()}]`);

for (const count of [65535, 65536, 65537]) {
    check(arrayOf(count));
    check(objectOf(count));
    check(`[${arrayOf(3)},${arrayOf(count)},${objectOf(3)},${objectOf(count)},[],{},${arrayOf(40)}]`);
}
