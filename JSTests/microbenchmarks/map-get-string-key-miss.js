// Map.prototype.get, Map.prototype.has and Set.prototype.has with keys that have the characters of the stored keys
// but are other strings, as the keys that a parser makes are: 8-bit keys of 5 to 9 characters, three of four of them absent from a table of 4000 keys.

function copy(string) {
    const codes = [];
    for (let i = 0; i < string.length; ++i)
        codes.push(string.charCodeAt(i));
    return String.fromCharCode.apply(null, codes);
}

const stored = [];
const lookup = [];
for (let i = 0; i < 4000; ++i)
    stored.push(copy('key-' + (i * 7919 % 100003)));
for (let i = 0; i < 1000; ++i)
    lookup.push(copy((i & 3 ? 'kez-' : 'key-') + (i * 7919 % 100003)));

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
if (expected !== 250 * 996 / 2 + 500)
    throw new Error('bad result: ' + expected);
for (let i = 0; i < 4000; ++i) {
    if (test(map, set, lookup) !== expected)
        throw new Error('bad result');
}
