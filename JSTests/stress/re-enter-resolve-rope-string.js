//@ runDefault("--gcMaxHeapSize=500000")
// Resolving a rope reports the memory of its characters, which can start a
// collection. The end of a collection writes out the stack of every error that
// has a dead function in it, and that resolves the ropes that name the functions.
// Here it is the same rope, so it must be complete before its memory is reported.

function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error("bad value: " + actual);
}

function makeError(name) {
    function dead() { return new Error; }
    dead.displayName = name;
    return dead();
}
noInline(makeError);

const half = "a".repeat(500000);
const errors = [];
for (let i = 0; i < 100; ++i) {
    const rope = half + i + "," + half;
    errors.push(makeError(rope));
    shouldBe(rope.charCodeAt(500000), 48 + +String(i)[0]);
    shouldBe(rope.length, 1000001 + String(i).length);
    if (errors.length > 3)
        errors.shift();
}
