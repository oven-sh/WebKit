//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/rounds.js", "caller relative");

// Code that was compiled for one kind of array meets every other kind, and does what the interpreter does.
const withProperty = array => Object.assign(array, { name: 1 });
const shifted = () => {
    const array = Array.from({ length: 300 }, (_, i) => i);
    array.shift();
    return array;
};
const withArrayStorage = () => {
    const array = Array.of(1, 2, 3);
    ensureArrayStorage(array);
    return array;
};
class Derived extends Array { }
const usual = [
    () => Array.of(1, 2, 3),
    () => Array.of(1.5, -0, -Infinity),
    () => Array.of("a", null, 3),
    () => [1, , 3],
    () => [1.5, , Infinity],
    () => new Array(3),
    withArrayStorage,
    () => withProperty([1, , 3]),
];
const others = [
    () => Object.preventExtensions(Array.of(1, 2, 3)),
    () => [1, 2, 3],
    () => ["a", , "c"],
    () => [],
    () => Object.setPrototypeOf([1, , 3], [7, 8, 9, 10]),
    () => Object.defineProperty(Array.of(1, 2, 3), 1, { get() { throw new RangeError; } }),
    () => Object.freeze([1, 2, 3]),
    () => Derived.of(1, 2, 3),
    () => ({ 0: 1, 1: 2, length: 2 }),
    shifted,
];
const expressions = ["a[i]", "a[i] * 2", "i in a", "a.length", "a[i] = v", "a[a.length] = v", "a.push(v)", "a.pop()", "a.shift()", "a.sort((x, y) => (String(x) < String(y)) - (String(x) > String(y)))", "[...a]", "Math.max.apply(null, a)", "([v, i] = a, [v, i])", "([v, i] = Array.prototype.entries.call(a), [v, i])"];

const show = value => Object.is(value, -0) ? "-0" : Object(value) === value ? `${value.length}:${[-1, 0, 1, 2, 3, 9].map(i => show(Object.getOwnPropertyDescriptor(value, i)?.value))}` : `${typeof value} ${value}`;
function outcome(func, array, index, value) {
    try {
        return show(func(array, index, value)) + show(array);
    } catch (error) {
        return error.name + show(array);
    }
}

for (const expression of expressions) {
    const reference = new Function("a", "i", "v", `"use strict"; return ${expression};`);
    noDFG(reference);
    for (const make of usual) {
        const value = make()[0];
        const func = optimized("a, i, v", `return ${expression};`, (func, turn) => func(make(), turn % 3, value));
        for (const other of [make, ...usual, ...others]) {
            for (const index of [0, 1, 2, 3, 9, -1])
                shouldBe(`${expression} ${outcome(func, other(), index, value)}`, `${expression} ${outcome(reference, other(), index, value)}`);
        }
    }
}

// An index can be -0.
const first = filled(3, 1);
const storeAtNegated = optimized("a, i", "a[-i] = 2; return currentTier();", (func, turn) => func(first, ~(turn & 1)));
shouldReachTier("a store at -0", () => storeAtNegated(first, 0));
