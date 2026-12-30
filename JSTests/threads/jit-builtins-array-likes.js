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
    for (const [first, second, expected] of [[0, 2, undefined], [2, 0, "a"]]) {
        const object = {
            0: "a",
            get length() {
                Object.defineProperty(this, "length", { value: second });
                return first;
            },
        };
        shouldBe([].values.call(object).next().value, expected);
    }
    return currentTier();
});
