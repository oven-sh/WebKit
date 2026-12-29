//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// A 16-bit key does not get its 8-bit atom. A thread finds the atom by the address of the key, which a later string can have.
const name = (i, dash) => `a${dash}key${dash}of${dash}a${dash}table${dash}${i}`;
const wide = i => name(i, "\u2014").replace(/\u2014/g, "-");
const count = 101, object = { };
for (let i = 0; i < count; ++i)
    object[name(i, "-")] = i;

function check(key, i) {
    shouldBe(Atomics.load(object, key), i);
    shouldBe(object[key], i);
    assert(key in object && Object.hasOwn(object, key) && !is8BitString(key));
}
noInline(check);

const shared = Array.from({ length: count }, (_, i) => wide(i));
inParallel(2, () => {
    const kept = [];
    for (let round = 0; round < 6; ++round) {
        const keys = Array.from({ length: count }, (_, i) => [wide((i + round) % count), (i + round) % count]);
        for (const [key, i] of [...keys, ...keys, ...kept])
            check(key, i);
        shared.forEach(check);
        kept.push(...keys.filter((_, i) => i % 7 === round));
        keys.length = 0;
        round % 3 ? edenGC() : fullGC();
    }
});

// The same for a key that is used once. Strings that have been hashed do not take its place as the latest.
for (let round = 0; round < 4; ++round) {
    (() => check(wide(round), round))();
    edenGC();
    for (const key of Array.from({ length: 1000 }, () => wide(count - 1))) {
        new Set([key]);
        shouldBe(object[key], count - 1);
    }
}

// A short part of a 16-bit text becomes 8-bit if it can.
for (const [word, isNarrow] of [["international", true], ["\xff".repeat(16), true], ["\xff".repeat(15) + "\u0100", false]]) {
    const part = ["\u2014", word, "."].join(" ").slice(2, -2);
    new Set([part]);
    shouldBe(is8BitString(part), isNarrow);
    shouldBe(part, word);
}
