//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// A Number object takes the slow path, which says what the handler has to give.
const numbers = [0, -0, 1, -1, 3, 0.5, -1.5, 2 ** 31 - 1, -(2 ** 31), 2 ** 31, 2 ** 53, 2 ** 62 + 1024, 2 ** 63 - 1024, 1024 - 2 ** 63, 2 ** 63, -(2 ** 63), 2 ** 63 + 2048, -(2 ** 63) - 2048, 5e-324, Infinity, -Infinity, NaN];
const operations = [(a, b) => a + b, (a, b) => a / b, a => -a, a => +a, a => --a, a => a--, (a, b) => a | b, (a, b) => a << b, (a, b) => a >>> b];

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

// The locals make the operands narrow, wide16 and wide32.
for (const locals of [1, 200, 33000]) {
    const names = Array.from({ length: locals }, (_, i) => "v" + i);
    const [isInstance, lengthOf, xOf] = ["a instanceof b", "a.length", "a.x"].map(text => new Function("a", "b", `var ${names}; return ${text};`));
    inParallel(2, () => {
        function Base() { }
        class Derived extends Base { }
        class Even { static [Symbol.hasInstance](value) { return !(value % 2); } }
        const base = new Base;
        const check = (value, constructor, expected) => {
            for (let i = 0; i < 5; ++i)
                shouldBe(isInstance(value, constructor), expected);
        };
        check(new Derived, Base, true);
        check(base, Derived, false);
        check(1, Base, false);
        check(2, Even, true);
        check(3, Even, false);
        check(base, Base.bind(null), true);
        check(base, Base, true);
        Base.prototype = { };
        check(base, Base, false);
        Object.defineProperty(Base, Symbol.hasInstance, { value: () => true });
        check(base, Base, true);
        shouldKeepThrowing(() => isInstance(base, 1), TypeError);
        shouldKeepThrowing(() => isInstance(base, () => { }), TypeError);
        shouldKeepThrowing(() => isInstance(base, { get [Symbol.hasInstance]() { throw new SyntaxError; } }), SyntaxError);

        for (const read of [lengthOf, xOf]) {
            shouldBe(read(new Proxy({ }, { get: () => 7 })), 7);
            shouldBe(read(1), undefined);
            shouldKeepThrowing(() => read(null), TypeError);
        }
    });
}
