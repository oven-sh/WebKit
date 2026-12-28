// Map.prototype.get, Map.prototype.has and Set.prototype.has with keys that have the characters of the stored keys
// but are other strings, as the keys that a parser makes are: 16-bit keys of 7 and of 100 characters.

function copy(string) {
    const codes = [];
    for (let i = 0; i < string.length; ++i)
        codes.push(string.charCodeAt(i));
    return String.fromCharCode.apply(null, codes);
}

const stored = [];
const lookup = [];
for (let i = 0; i < 1000; ++i) {
    let key = '\u3042\u3044-' + (10000 + i * 7919 % 89989);
    if (i & 1)
        key = key.padEnd(100, '\u3046');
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
for (let i = 0; i < 2000; ++i) {
    if (test(map, set, lookup) !== expected)
        throw new Error('bad result');
}
