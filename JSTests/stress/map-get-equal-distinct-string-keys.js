// Map.prototype.get, Map.prototype.has and Set.prototype.has with a string key that has the characters of a stored
// key but is another string: DFG and FTL compare the two strings in their walk of the chain.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error('bad value: ' + actual + ' expected: ' + expected + ' ' + message);
}

function mapGet(map, key) { return map.get(key); }
noInline(mapGet);
function mapHas(map, key) { return map.has(key); }
noInline(mapHas);
function setHas(set, key) { return set.has(key); }
noInline(setHas);

// The same three with a key that is not always a string: the Cell and the Untyped case of the compilers.
function mapGetAnyCell(map, key) { return map.get(key); }
noInline(mapGetAnyCell);
function mapGetAny(map, key) { return map.get(key); }
noInline(mapGetAny);
function setHasAnyCell(set, key) { return set.has(key); }
noInline(setHasAnyCell);
function setHasAny(set, key) { return set.has(key); }
noInline(setHasAny);

// A string with the same characters in a StringImpl of its own, which is no rope and has no hash yet.
function copy(string) {
    const codes = [];
    for (let i = 0; i < string.length; ++i)
        codes.push(string.charCodeAt(i));
    return String.fromCharCode.apply(null, codes);
}

// The same characters as a part of a 16-bit string: a string of more than 12 characters keeps the 16-bit buffer.
function wide(string) {
    const longer = '\u0100' + string;
    longer.charCodeAt(0);
    return longer.slice(1);
}

function withCharacterAt(string, index, character) {
    return string.slice(0, index) + character + string.slice(index + 1);
}

const alphabet = 'abcdefghijklmnopqrstuvwxyz0123456789';
function latin1OfLength(length, seed) {
    let result = '';
    for (let i = 0; i < length; ++i)
        result += alphabet[(seed + i * 7) % alphabet.length];
    return result;
}

function utf16OfLength(length, seed) {
    let result = '';
    for (let i = 0; i < length; ++i)
        result += String.fromCharCode(0x3042 + (seed + i * 7) % 80);
    return result;
}

const lengths = [1, 2, 3, 4, 5, 6, 7, 8, 9, 12, 13, 15, 16, 17, 23, 24, 25, 31, 32, 33, 64, 100, 1024];

const stored = [];
for (const length of lengths) {
    for (let seed = 0; seed < 3; ++seed) {
        stored.push(latin1OfLength(length, seed));
        stored.push(utf16OfLength(length, seed));
    }
}
// 5 buckets of 8: the chains are long, and a walk passes other strings before it ends.
const filler = [];
for (let i = 0; i < 40; ++i)
    filler.push('filler-' + i);

const symbol = Symbol('key');
const object = { };

function makeMap() {
    const map = new Map();
    for (let i = 0; i < stored.length; ++i)
        map.set(stored[i], i);
    for (const key of filler)
        map.set(key, key);
    map.set(symbol, 'symbol');
    map.set(object, 'object');
    map.set(42, 'number');
    map.set(10n, 'bigint');
    return map;
}

function makeSet() {
    const set = new Set();
    for (const key of stored)
        set.add(key);
    for (const key of filler)
        set.add(key);
    set.add(symbol);
    set.add(object);
    set.add(42);
    set.add(10n);
    return set;
}

const map = makeMap();
const set = makeSet();

// For each stored key: another string with its characters, the same in the other width, strings of its length
// that differ from it in the first, a middle and the last character, and a string that is one character longer.
const present = [];
const absent = [];
for (let i = 0; i < stored.length; ++i) {
    const key = stored[i];
    present.push([copy(key), i]);
    present.push([wide(copy(key)), i]);
    present.push([key, i]);
    const other = key.charCodeAt(0) < 0x100 ? 'Z' : '\u3100';
    for (const index of [0, key.length >> 1, key.length - 1]) {
        absent.push(withCharacterAt(key, index, other));
        absent.push(wide(withCharacterAt(key, index, other)));
    }
    absent.push(key + other);
}
function check(map, set) {
    for (const [key, value] of present) {
        shouldBe(mapGet(map, key), value, key);
        shouldBe(mapHas(map, key), true, key);
        shouldBe(setHas(set, key), true, key);
        shouldBe(mapGetAnyCell(map, key), value, key);
        shouldBe(mapGetAny(map, key), value, key);
        shouldBe(setHasAnyCell(set, key), true, key);
        shouldBe(setHasAny(set, key), true, key);
    }
    for (const key of absent) {
        shouldBe(mapGet(map, key), undefined, key);
        shouldBe(mapHas(map, key), false, key);
        shouldBe(setHas(set, key), false, key);
        shouldBe(mapGetAnyCell(map, key), undefined, key);
        shouldBe(mapGetAny(map, key), undefined, key);
        shouldBe(setHasAnyCell(set, key), false, key);
        shouldBe(setHasAny(set, key), false, key);
    }
    shouldBe(mapGetAnyCell(map, symbol), 'symbol');
    shouldBe(mapGetAnyCell(map, object), 'object');
    shouldBe(mapGetAnyCell(map, { }), undefined);
    shouldBe(setHasAnyCell(set, symbol), true);
    shouldBe(setHasAnyCell(set, { }), false);
    shouldBe(mapGetAny(map, 42), 'number');
    shouldBe(mapGetAny(map, 42.5), undefined);
    shouldBe(mapGetAny(map, 10n), 'bigint');
    shouldBe(mapGetAny(map, 11n), undefined);
    shouldBe(mapGetAny(map, symbol), 'symbol');
    shouldBe(mapGetAny(map, undefined), undefined);
    shouldBe(setHasAny(set, 42), true);
    shouldBe(setHasAny(set, 10n), true);
    shouldBe(setHasAny(set, object), true);
    shouldBe(setHasAny(set, null), false);
}

const rounds = Math.max(20, testLoopCount / 20);
for (let i = 0; i < rounds; ++i)
    check(map, set);

// Two strings with the same hash in one chain, stored in both orders.
for (const [first, second] of [['key-1655', 'key-3647'], ['key-3647', 'key-1655']]) {
    const sameHash = new Map([[first, 1], [second, 2]]);
    const sameHashSet = new Set([first]);
    for (let i = 0; i < testLoopCount; ++i) {
        shouldBe(mapGet(sameHash, copy(first)), 1);
        shouldBe(mapGet(sameHash, copy(second)), 2);
        shouldBe(mapHas(sameHash, copy(second)), true);
        shouldBe(setHas(sameHashSet, copy(first)), true);
        shouldBe(setHas(sameHashSet, copy(second)), false);
    }
}

// A deleted entry in the chain, and a key stored again as another string.
{
    const churn = makeMap();
    const churnSet = makeSet();
    for (let i = 0; i < stored.length; i += 2) {
        churn.delete(stored[i]);
        churnSet.delete(stored[i]);
    }
    for (let round = 0; round < rounds; ++round) {
        for (let i = 0; i < stored.length; ++i) {
            const key = copy(stored[i]);
            shouldBe(mapGet(churn, key), i % 2 ? i : undefined, key);
            shouldBe(mapHas(churn, key), !!(i % 2), key);
            shouldBe(setHas(churnSet, key), !!(i % 2), key);
        }
    }
    for (let i = 0; i < stored.length; i += 2) {
        churn.set(copy(stored[i]), -i);
        churnSet.add(copy(stored[i]));
    }
    for (let round = 0; round < rounds; ++round) {
        for (let i = 0; i < stored.length; ++i) {
            const key = copy(stored[i]);
            shouldBe(mapGet(churn, key), i % 2 ? i : -i, key);
            shouldBe(setHas(churnSet, key), true, key);
        }
    }
}

// A stored key whose StringImpl has no hash yet. The compiler folds the hash of a constant key and does not store
// it in the string, so the key must be stored first by compiled code, as a constant. Each of these functions has a
// string of its own as that constant, and it runs with null in place of the map until it is compiled.
function setInMap(map, key, value) {
    if (map === null)
        return;
    map.set(key, value);
}
function addToSet(set, key) {
    if (set === null)
        return;
    set.add(key);
}
function makeStore(key, index) {
    const store = new Function('setInMap', 'addToSet', 'key', 'return function store' + index + '(map, set, value) { setInMap(map, key, value); addToSet(set, key); };')(setInMap, addToSet, key);
    noInline(store);
    return store;
}
{
    const unhashed = [];
    for (const length of [1, 2, 3, 4, 7, 8, 9, 16, 17, 40]) {
        unhashed.push(copy(latin1OfLength(length, 5)));
        unhashed.push(copy(utf16OfLength(length, 5)));
    }
    const stores = unhashed.map(makeStore);
    const warmUpMap = new Map();
    const warmUpSet = new Set();
    for (let i = 0; i < testLoopCount; ++i) {
        setInMap(warmUpMap, i & 7, i);
        addToSet(warmUpSet, i & 7);
        for (const store of stores)
            store(null, null, i);
    }
    // A table that grows computes the hash of each of its keys: every key gets a map and a set of its own.
    const maps = unhashed.map(() => new Map());
    const sets = unhashed.map(() => new Set());
    for (let i = 0; i < unhashed.length; ++i)
        stores[i](maps[i], sets[i], i);

    const others = 'ABCDEFGHIJKLMNOP';
    for (let round = 0; round < rounds; ++round) {
        // No lookup here has a stored key itself as its key: that would compute the hash of the stored key.
        for (let i = 0; i < unhashed.length; ++i) {
            const key = unhashed[i];
            shouldBe(mapGet(maps[i], copy(key)), i, key);
            shouldBe(mapGet(maps[i], wide(copy(key))), i, key);
            shouldBe(mapHas(maps[i], copy(key)), true, key);
            shouldBe(mapGetAny(maps[i], copy(key)), i, key);
            shouldBe(setHas(sets[i], copy(key)), true, key);
            // Some of these are in the bucket of the stored key.
            const other = others[round % others.length];
            for (const index of [0, key.length >> 1, key.length - 1]) {
                shouldBe(mapGet(maps[i], withCharacterAt(key, index, other)), undefined, key);
                shouldBe(mapHas(maps[i], wide(withCharacterAt(key, index, other))), false, key);
                shouldBe(setHas(sets[i], withCharacterAt(key, index, other)), false, key);
            }
            shouldBe(mapGet(maps[i], key + other), undefined, key);
        }
    }
}

// A stored key with 8-bit characters in a 16-bit buffer, and a key with the same characters in an 8-bit buffer.
{
    const wideKeys = new Map();
    const wideSet = new Set();
    const narrow = [13, 16, 17, 40, 200].map(length => latin1OfLength(length, 9));
    for (let i = 0; i < narrow.length; ++i) {
        wideKeys.set(wide(narrow[i]), i);
        wideSet.add(wide(narrow[i]));
    }
    for (let round = 0; round < testLoopCount / 10; ++round) {
        for (let i = 0; i < narrow.length; ++i) {
            shouldBe(mapGet(wideKeys, copy(narrow[i])), i);
            shouldBe(setHas(wideSet, copy(narrow[i])), true);
            shouldBe(mapHas(wideKeys, copy(withCharacterAt(narrow[i], i, 'Z'))), false);
        }
    }
}

// A key that is still a rope when the lookup starts.
{
    const ropes = new Map();
    for (let i = 0; i < 100; ++i)
        ropes.set('rope-key-' + i, i);
    for (let round = 0; round < testLoopCount / 10; ++round) {
        for (let i = 0; i < 100; ++i) {
            shouldBe(mapGet(ropes, 'rope-key-' + i), i);
            shouldBe(mapHas(ropes, 'rope-kez-' + i), false);
        }
    }
}
