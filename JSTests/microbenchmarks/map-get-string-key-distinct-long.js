// Map.prototype.get, Map.prototype.has and Set.prototype.has with keys that have the characters of the stored keys
// but are other strings, as the keys that a parser makes are: 8-bit keys of 36, of 64 and of 1024 characters.

function copy(string) {
    const codes = [];
    for (let i = 0; i < string.length; ++i)
        codes.push(string.charCodeAt(i));
    return String.fromCharCode.apply(null, codes);
}

const stored = [];
const lookup = [];
for (let i = 0; i < 300; ++i) {
    const key = ('key-' + (i * 7919 % 100003)).padEnd([36, 64, 1024][i % 3], 'abcdefgh');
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
if (expected !== 300 * 299 / 2 + 600)
    throw new Error('bad result: ' + expected);
for (let i = 0; i < 4000; ++i) {
    if (test(map, set, lookup) !== expected)
        throw new Error('bad result');
}
