//@ requireOptions("--useJITProtectionKey=1", "--zeroExecutableMemoryOnFree=1")

function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error("bad value: " + actual + ", expected " + expected);
}

const prototype = { step() { return 1; } };
function test(object) {
    return object.value + object.step();
}
noInline(test);

const objects = Array.from({ length: 6 }, (_, i) => ({ __proto__: prototype, ["shape" + i]: i, value: i }));
for (let step of [1, 2.5, "3"]) {
    prototype.step = () => step;
    for (let i = 0; i < testLoopCount; ++i)
        shouldBe(test(objects[i % objects.length]), i % objects.length + step);
    shouldBe(new RegExp(`^${step}+$`).test(step), true);
    fullGC();
}
