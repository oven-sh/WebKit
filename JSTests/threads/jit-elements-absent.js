//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/rounds.js", "caller relative");

// Code that has met absent elements still finds the ones that are there, and those that are inherited.
const undecided = length => Reflect.construct(Array, [length]);
noDFG(undecided);
const checksOfInheritance = [];

for (const value of [1, 1.5, "a", undefined]) {
    const array = filled(4, value);
    delete array[1];
    const has = optimized("a, i", "return i in a;", (func, turn) => shouldBe(func(array, turn % 6), [0, 2, 3].includes(turn % 6)));
    shouldBe([0, 1, 4, -1].map(i => has(array, i)).join(), "true,false,false,false");
    checksOfInheritance.push(() => assert(has(array, 1)));

    // An element that only moves is never missed.
    race(Math.min(testLoopCount, 4), () => filled(100, value), a => {
        for (let i = 0; i < 20; ++i)
            a.unshift(a.shift(), a.pop());
    }, a => assert(has(a, 0) && has(a, 97)));

    // Nor in a long array, whose start moves.
    const shifted = () => {
        const a = filled(301, value);
        a.shift();
        return a;
    };
    const sample = shifted();
    const isWhole = optimized("a, value", "return a[0] === value && 298 in a && !(300 in a) && a.length >= 299;", func => assert(func(sample, value)));
    race(Math.min(testLoopCount, 4), shifted, a => {
        for (let i = 0; i < 50; ++i)
            a.unshift(a.shift());
    }, a => assert(isWhole(a, value)));
}

const get = optimized("a, i", "return a[i];", (func, turn) => shouldBe(func(undecided(3), turn % 5), undefined));
shouldBe(get(undecided(3).fill(7), 1), 7);
shouldBe(get(Object.assign(undecided(3), { [-1]: 7 }), -1), 7);
checksOfInheritance.push(() => shouldBe(get(undecided(3), 1), "inherited"));

for (const callee of ["function () { return arguments[i]; }", "(...rest) => rest[i]"]) {
    const read = optimized("i, x", `return (${callee})(x);`, (func, turn) => shouldBe(func(turn % 3, turn), turn % 3 ? undefined : turn));
    shouldBe(read(0, "x"), "x");
    shouldBe(read(1, "x"), undefined);
    checksOfInheritance.push(() => shouldBe(read(1, "x"), "inherited"));
}

function second(a, b) {
    "use strict";
    return arguments[1] ?? currentTier();
}
noInline(second);
shouldReachTier("a missing argument", () => second(1));

new Thread(() => { Object.prototype[1] = "inherited"; }).join();
checksOfInheritance.forEach(check => check());
