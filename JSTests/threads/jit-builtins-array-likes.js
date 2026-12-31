//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// The end of an array-like takes no exit. One in next() would count against all its callers.
const arrayLike = { 0: 1, 1: 2, length: 1, [Symbol.iterator]: [].values };
function iterate() {
    for (const value of arrayLike) { }
    return currentTier();
}
noInline(iterate);
shouldReachTier("the loop", iterate);
for (let i = 0; i < 1000; ++i)
    iterate();
shouldBe(reoptimizationRetryCount(iterate) + (requiredTier >= 2 && reoptimizationRetryCount([].values().next)), 0);

// A step reads the length once, also if its getter replaces itself.
shouldReachTier("the step", () => {
    const values = [];
    for (const [first, second] of [[0, 2], [2, 0]]) {
        const object = {
            0: "a",
            get length() {
                Object.defineProperty(this, "length", { value: second });
                return first;
            },
        };
        values.push([].values.call(object).next().value);
    }
    shouldBe(values[0], undefined);
    shouldBe(values[1], "a");
    return currentTier();
});
