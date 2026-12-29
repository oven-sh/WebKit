//@ skip unless $architecture == "x86_64" # Elsewhere two reads of different places can pass each other.
//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--useJSThreadInlineJoin=0")
load("./resources/rounds.js", "caller relative");

// A function of Array.prototype is one step: a read that shows a part of it is followed by none that shows the array as it was.
// Longer arrays are not shifted in place.
const size = 120;
const rounds = Math.min(testLoopCount, 6);
const changes = {
    shift: array => array.shift(),
    unshift: array => array.unshift(array[7]),
    remove: array => array.splice(0, 2),
    insert: array => array.splice(0, 0, array[7], array[8]),
    reverse: array => array.reverse(),
    sort: array => array.sort(),
    copyWithin: array => array.copyWithin(0, 2),
    fill: array => array.fill(array[7]),
};

function test(valueAt, other, store = "") {
    const values = Array.from({ length: size }, (_, i) => valueAt(999 - i));
    const make = () => {
        const array = filled(size + 2, values[0]);
        array.length = size;
        return Object.assign(array, values);
    };
    const look = new Function("array", `return [array[1], ${other}]`);
    const before = look(make());
    const side = make();
    const body = `
        let isTorn = 0;
        for (let i = 0; i < turns; ++i) {
            ${store};
            const first = array[1], second = ${other}, third = array[1];
            isTorn |= ((first !== one) & (second === other)) | ((second !== other) & (third === one));
        }
        return isTorn;`;
    const sample = make();
    const watch = optimized("array, alias, side, one, other, spare, turns", body, func => func(sample, sample, side, ...before, values[100], 2));
    for (const [name, change] of Object.entries(changes)) {
        const changed = make();
        change(changed);
        if (look(changed)[1] === before[1])
            continue;
        race(rounds, make, change, array => {
            if (watch(array, array, side, ...before, values[100], 500))
                throw new Error(`array[1] and ${other} show ${name} half done, with ${before[0]} and "${store}"`);
        });
    }
}

for (const valueAt of [i => i, i => i + 0.5, String]) {
    test(valueAt, "array.length");
    test(valueAt, "array[59]");
}

// The reads are behind a write, or in a loop that holds an array.
for (const store of ["array[100] = spare", "alias[100] = spare", "side[0] = array[100]; side[1] = array[100]"])
    test(i => i, "array[59]", store);
