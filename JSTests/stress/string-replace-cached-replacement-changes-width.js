// A result of a replacer call can change its width while a later call runs: a flat string that is used as a
// property key takes the characters of the atom that the key already has, and that atom can be 16-bit where the
// string was 8-bit, or the other way round. A rope or a substring keeps the width it was made with when that happens
// to a string below it. The widths are read after the last call, and a rope or a substring is written by narrowing.

function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error("bad value: " + JSON.stringify(actual).slice(0, 80));
}

function flat8Bit(content) {
    return content.split("").join("");
}

function flat16Bit(content) {
    let flat = String.fromCharCode(0x3042) + content;
    Symbol(flat);
    let wide = flat.slice(1);
    Symbol(wide);
    return wide;
}

function rope(a, b) {
    return a + b;
}
noInline(rope);

let table = {};
let index = 0;

// Every loop that calls a replacer: a regexp with and without a capture, a bound replacer, and a string search.
let loops = [
    (subject, replacer) => subject.replace(/x/g, replacer),
    (subject, replacer) => subject.replace(/(x)/g, replacer),
    (subject, replacer) => subject.replace(/x/g, replacer.bind(null)),
    (subject, replacer) => subject.replaceAll("x", replacer),
];

// The result of the first call is the key itself, a rope with the key as a fiber, or a substring of the key.
let shapes = {
    flat: key => [key, ""],
    rope: key => [rope(key, "!"), "!"],
    substring: key => [key.slice(1), ""],
};

function test(loop, filler, makeAtom, makeReplacement, shape) {
    let name = "property-name-" + index++;
    table[makeAtom(name)] = 1;
    let key = makeReplacement(name);
    let [replacement, suffix] = shapes[shape](key);
    let expected = (shape === "substring" ? name.slice(1) : name) + suffix;
    let count = 0;
    let result = loop(flat8Bit("x" + filler + "x" + filler + "x"), function () {
        if (++count === 1)
            return replacement;
        table[key] = 2;
        return count;
    });
    shouldBe(count, 3);
    shouldBe(result, expected + filler + "2" + filler + "3");
}

// The subjects are above and below the length at which a global regexp replace takes the string replace cache.
for (let loop of loops) {
    for (let filler of [".".repeat(2048), "........", ""]) {
        for (let shape in shapes) {
            test(loop, filler, flat16Bit, flat8Bit, shape);
            test(loop, filler, flat8Bit, flat16Bit, shape);
        }
    }
}
