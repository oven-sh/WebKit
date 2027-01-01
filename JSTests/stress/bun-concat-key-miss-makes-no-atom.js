//@ skip if not $jitTests
//@ run("dfg", "--useConcurrentJIT=false", "--useFTLJIT=false")
//@ run("ftl", "--useConcurrentJIT=false", "--useFTLJIT=true", "--thresholdForFTLOptimizeAfterWarmUp=1000")

// A site whose joined keys keep being new atoms looks them up by their characters instead.

function shouldBe(actual, expected, message) {
    if (actual !== expected)
        throw new Error(message + ": expected " + expected + " but got " + actual);
}

let serial = 0;

// The key has no other user in the optimized code. It is only seen behind the OSR exit for a string in box.value.
function lastKeyIsRope(key, read, object, idAt) {
    const f = new Function("object", "prefix", "id", "box", `
        // ${serial++}
        const key = ${key};
        const result = ${read};
        if (typeof (box.value + 1) === "string")
            return key;
        return result;
    `);
    noInline(f);

    const prefix = "prefix" + serial + "_";
    const box = { value: 0 };
    const count = 30000;
    for (let i = 0; i < count; ++i) {
        box.value = i;
        f(object, prefix, idAt(i), box);
    }
    box.value = "";
    const lastKey = f(object, prefix, idAt(count), box);
    shouldBe(typeof lastKey, "string", read);
    return isRope(lastKey);
}
noDFG(lastKeyIsRope);

const keys = [`"key" + id`, `id + "key"`, `prefix + id`, "`key${id}!`", "`${prefix}:${id}`", `"\\u3042" + id`, `"${"long".repeat(20)}" + id`];
const reads = ["object[key]", "key in object", "Object.prototype.hasOwnProperty.call(object, key)"];
const newId = i => String(serial * 100000 + i);

for (const key of keys)
    shouldBe(lastKeyIsRope(key, reads[0], { a: 1 }, newId), true, key);
for (const read of reads)
    shouldBe(lastKeyIsRope(keys[0], read, { a: 1 }, newId), true, read);

const names = { };
for (let i = 0; i < 2000; ++i)
    names["key" + i] = i;
shouldBe(lastKeyIsRope(keys[0], reads[0], names, i => i % 11 === 1 ? String(i % 2000) : newId(i)), true, "few hits");
shouldBe(lastKeyIsRope(keys[0], reads[0], names, i => i % 2 ? String(i % 2000) : newId(i)), false, "as many hits as misses");
shouldBe(lastKeyIsRope(keys[0], reads[0], names, i => String(-1 - i % 100)), false, "the same misses again and again");
shouldBe(lastKeyIsRope(keys[0], "object[key] || key.length", { }, newId), false, "another user");

// No cache keeps the atom of a key that a dictionary lacks, so one that only optimized code has made has a single owner.
const dictionary = { };
for (let i = 0; i < 2000; ++i)
    dictionary["name" + i] = i;
shouldBe(lastKeyIsRope(keys[0], reads[2], dictionary, i => (i < 20000 ? "early" : "late") + i % 4), false, "the same misses in a dictionary");
shouldBe(lastKeyIsRope(keys[0], reads[2], Object.create(new Proxy({ }, { })), newId), true, "own property, exotic prototype");
