//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// A Number object takes the slow path, which says what the handler has to give.
const numbers = [0, -0, 1, -1, 3, 0.5, -1.5, 2 ** 31 - 1, -(2 ** 31), 2 ** 31, 2 ** 53, 5e-324, Infinity, -Infinity, NaN];
const operations = [(a, b) => a + b, (a, b) => a / b, a => -a, a => +a, a => --a, a => a--];

function shouldKeepThrowing(func, errorType) {
    for (let i = 0; i < 5; ++i)
        shouldThrow(func, errorType);
}

inParallel(2, () => {
    "use strict";
    for (const operation of operations) {
        for (const a of numbers) {
            for (const b of numbers)
                shouldBe(operation(a, b), operation(Object(a), Object(b)));
        }
    }

    // What a thunk leaves to its host function throws on the calling thread.
    for (const func of [Math.floor, Math.sqrt, Math.max, isNaN, String.fromCharCode, "".charAt, "".charCodeAt, "".indexOf, [].push])
        shouldKeepThrowing(() => func.call(null, Symbol()), TypeError);
    shouldKeepThrowing(class { }.bind(null), TypeError);
    shouldKeepThrowing(() => Object.freeze([1]).push(2), TypeError);

    const count = (...values) => values.length;
    const object = {
        get throws() { throw new SyntaxError; },
        get recurses() { return this.recurses + 1; },
        get tailCalls() { return count(1, 2, 3, 4, 5, 6, 7); },
        get tailCallsWithSpread() { return count(...numbers); },
    };
    const bound = function (a, b, c) { return [this, a, c].join(); }.bind("this");
    shouldKeepThrowing(() => object.throws, SyntaxError);
    shouldThrow(() => object.recurses, RangeError);
    for (let i = 0; i < 5; ++i) {
        shouldBe(object.tailCalls + object.tailCallsWithSpread, 7 + numbers.length);
        shouldBe(bound(i), `this,${i},`);
        shouldBe("aé€"[i - 1], [undefined, "a", "é", "€"][i]);
    }
});
