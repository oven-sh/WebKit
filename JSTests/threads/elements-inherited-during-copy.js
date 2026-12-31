//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/rounds.js", "caller relative");

// The array has or inherits element 2 at every moment. It is too long for trySpreadShortArray().
function test(copy)
{
    for (const value of [3, 3.5, "3"]) {
        const holder = { __proto__: Array.prototype, 2: value };
        race(Math.min(testLoopCount, 40), () => filled(40, value), array => {
            Object.setPrototypeOf(array, holder);
            delete array[2];
        }, array => shouldBe(+copy(array)[2], +value));
    }
}

test(array => [...array]);
test(array => [].concat([], array));
// Only the first argument stays locked. The others lengthen the time between measuring and copying.
const e = [];
test(array => [].concat(e, array, e, e, e, e, e, e, e, e));
test(array => Float64Array.from(array));
test(array => new Float64Array(array));
test(array => Array.from(array));
