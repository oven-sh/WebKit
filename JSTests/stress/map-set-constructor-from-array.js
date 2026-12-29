function shouldBe(actual, expected) {
    if (!Object.is(actual, expected))
        throw new Error(`bad value: ${String(actual)}, expected ${String(expected)}`);
}

function shouldThrow(func, errorType) {
    let error;
    try {
        func();
    } catch (e) {
        error = e;
    }
    shouldBe(error instanceof errorType, true);
}

function shouldMatch(actual, expected) {
    shouldBe(actual.size, expected.size);
    let entries = actual.entries();
    for (let [key, value] of expected.entries()) {
        let entry = entries.next().value;
        shouldBe(entry[0], key);
        shouldBe(entry[1], value);
        shouldBe(actual.has(key), true);
    }
    shouldBe(entries.next().done, true);
}

function testSet(array) {
    let actual = new Set(array);
    let expected = new Set;
    for (let key of array)
        expected.add(key);
    shouldMatch(actual, expected);
    for (let set of [actual, expected])
        set.add("later").delete(array[0]);
    shouldMatch(actual, expected);
}

function testMap(pairs) {
    let actual = new Map(pairs);
    let expected = new Map;
    for (let pair of pairs)
        expected.set(pair[0], pair[1]);
    shouldMatch(actual, expected);
    for (let map of [actual, expected])
        map.set("later", 1).delete(pairs[0]?.[0]);
    shouldMatch(actual, expected);
}

// The constructors are the same C++ in every tier, and compiling these would take most of the test's time.
for (let func of [shouldMatch, testSet, testMap])
    noDFG(func);

function test(makeKeys) {
    testSet(makeKeys());
    testMap(Array.from(makeKeys(), (key, i) => [key, i]));
}

function rope(a, b) {
    return a + b;
}
noInline(rope);

let objects = Array.from({ length: 17 }, () => ({ }));
let symbols = Array.from({ length: 17 }, () => Symbol());

// Both sides of the sizes at which the table grows.
for (let [length, distinct] of [[0, 0], [1, 1], [4, 4], [5, 1], [5, 4], [5, 5], [6, 5], [16, 16], [17, 16], [17, 17]]) {
    for (let makeKey of [i => i, i => i + 0.5, i => rope("key", i), i => BigInt(i) << 70n, i => objects[i], i => symbols[i]])
        test(() => Array.from({ length }, (_, i) => makeKey(i % distinct)));
}

// An early duplicate starts with the initial table, which then grows three times.
test(() => Array.from({ length: 130 }, (_, i) => i >> 1));

// Keys are normalized.
test(() => [-0, 0, 0.5, 1, 2]);
test(() => [-0, NaN, 0, -NaN, undefined, null, true, false, "", "0", 0n]);
shouldBe(new Set([-0, 0.5]).values().next().value, 0);
shouldBe(new Set([0.5, 1, 2, 3, 4]).has(1), true);

// Arrays that store unboxed doubles, where NaN marks a hole.
function doubles(...numbers) {
    let array = [0.5];
    for (let i = 0; i < numbers.length; ++i)
        array[i] = numbers[i];
    if ($vm.allowDoubleShape())
        shouldBe($vm.indexingMode(array), "ArrayWithDouble");
    return array;
}

function withHole(array, index) {
    delete array[index];
    if ($vm.allowDoubleShape())
        shouldBe($vm.indexingMode(array), "ArrayWithDouble");
    return array;
}

function shouldBeList(iterable, expected) {
    let actual = [...iterable];
    shouldBe(actual.length, expected.length);
    for (let i = 0; i < expected.length; ++i)
        shouldBe(actual[i], expected[i]);
}

shouldBeList(new Set([1.5]), [1.5]);
shouldBeList(new Set(doubles(-0, 0, 1, 1, 2 ** 31, Infinity, -Infinity)), [0, 1, 2 ** 31, Infinity, -Infinity]);
for (let integer of [0, 1, -1, 2 ** 31 - 1, -(2 ** 31)]) {
    shouldBe(new Set(doubles(integer)).has(integer | 0), true);
    shouldBe(new Map([doubles(integer, 1.5)]).get(integer | 0), 1.5);
}
shouldBeList(new Set(withHole(doubles(1.5, 2.5, 3.5), 0)), [undefined, 2.5, 3.5]);
shouldBeList(new Set(withHole(doubles(1.5, 2.5, 3.5), 2)), [1.5, 2.5, undefined]);
shouldBeList(new Set(withHole(doubles(1, 2, 3, 4, 5, 6, 7), 5)), [1, 2, 3, 4, 5, undefined, 7]);
shouldBeList(new Set([1.5, NaN, , NaN]), [1.5, NaN, undefined]);
shouldBeList(...new Map([doubles(-0, -0)]), [0, -0]);
shouldBeList(...new Map([doubles(1.5)]), [1.5, undefined]);
shouldBeList(...new Map([withHole(doubles(1.5, 2.5), 0)]), [undefined, 2.5]);
shouldBeList(...new Map([withHole(doubles(1.5, 2.5), 1)]), [1.5, undefined]);
shouldBeList(...new Map([Object.setPrototypeOf(withHole(doubles(1.5, 2.5), 0), ["inherited"])]), ["inherited", 2.5]);
shouldBeList(...new Map([Object.setPrototypeOf(doubles(1.5), [0, "inherited"])]), [1.5, "inherited"]);
shouldBeList(...new Map([[NaN, NaN]]), [NaN, NaN]);
shouldThrow(() => new Map(doubles(1.5)), TypeError);

// Arrays of other shapes.
test(() => new Array(6));
let otherRealm = createGlobalObject();
function toShortenedArrayStorage(array) {
    ensureArrayStorage(array);
    array.length -= 2;
    return array;
}
for (let reshape of [Object.freeze, Object.seal, Object.preventExtensions, array => otherRealm.Array.from(array), toShortenedArrayStorage]) {
    testSet(reshape(Array.from({ length: 8 }, (_, i) => i)));
    testMap(reshape(Array.from({ length: 8 }, (_, i) => [i, -i])));
}

for (let index = 0; index < 7; ++index) {
    let makePairs = () => Array.from({ length: 7 }, (_, i) => [i, -i]);

    for (let array of [[1, 2, 3, 4, 5, 6, 7], [1.5, 2, 3, 4, 5, 6, 7], ["a", "b", "c", "d", "e", "f", "g"]]) {
        delete array[index];
        testSet(array);
    }

    for (let pair of [[], ["key"], [, "value"], [0.5, 1.5], ["key", "value", "extra"], { 0: "key", 1: "value" }, { 0: 0.5, 1: 1.5 }, Object.freeze(["key", "value"]), Uint8Array.of(8, 9), BigInt64Array.of(8n, 9n), new String("kv"), new Proxy(["key", "value"], { }), Object.create(["key", "value"])])
        testMap(makePairs().with(index, pair));

    for (let notAPair of [undefined, null, 1, "kv"])
        shouldThrow(() => new Map(makePairs().with(index, notAPair)), TypeError);

    let pairsWithHole = makePairs();
    delete pairsWithHole[index];
    shouldThrow(() => new Map(pairsWithHole), TypeError);

    // Getters run once and in order. What they change is seen in the later elements only.
    let log = [];
    let pairs = makePairs();
    pairs[index] = {
        get 0() {
            log.push("key");
            pairs.fill(["replaced", 0]).push(["appended", 0]);
            return "key";
        },
        get 1() {
            log.push("value");
        },
    };
    let before = Array.from({ length: index }, (_, i) => i);
    shouldBe([...new Map(pairs).keys()].join(), [...before, "key", ...(index < 6 ? ["replaced"] : []), "appended"].join());
    shouldBe(log.join(), "key,value");

    let keys = [0, 1, 2, 3, 4, 5, 6];
    Object.defineProperty(keys, index, {
        get() {
            keys.length = 0;
            return "last";
        },
    });
    shouldBe([...new Set(keys)].join(), [...before, "last"].join());
}
