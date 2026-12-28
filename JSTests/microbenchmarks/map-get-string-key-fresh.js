// Map.prototype.get, Map.prototype.has and Set.prototype.has with keys that have the characters of the stored keys
// but are other strings, as the keys that a parser makes are: 8-bit keys of 5 to 9 characters, each made for one round of lookups.

function copy(string) {
    const codes = [];
    for (let i = 0; i < string.length; ++i)
        codes.push(string.charCodeAt(i));
    return String.fromCharCode.apply(null, codes);
}

const stored = [];
let lookup = [];
for (let i = 0; i < 1000; ++i) {
    const key = 'key-' + (i * 7919 % 100003);
    stored.push(copy(key));
    lookup.push(copy(key));
}

const map = new Map();
const set = new Set();
for (let i = 0; i < stored.length; ++i) {
    map.set(stored[i], i);
    set.add(stored[i]);
}

function test(map, set, keys) {
    let result = 0;
    for (let i = 0; i < keys.length; ++i) {
        const key = keys[i];
        const value = map.get(key);
        if (value !== undefined)
            result += value;
        if (map.has(key))
            ++result;
        if (set.has(key))
            ++result;
    }
    return result;
}
noInline(test);

const expected = test(map, set, lookup);
if (expected !== 1000 * 999 / 2 + 2000)
    throw new Error('bad result: ' + expected);
for (let i = 0; i < 400; ++i) {
    lookup = stored.map(copy);
    if (test(map, set, lookup) !== expected)
        throw new Error('bad result');
}
