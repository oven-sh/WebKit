//@ requireOptions("--useV8ErrorMessages=1")
function shouldThrow(func, expected, times = 200) {
    for (let i = 0; i < times; ++i) {
        let actual;
        try {
            func();
        } catch (error) {
            actual = String(error);
        }
        if (actual !== expected)
            throw new Error(`bad error: ${actual}, expected ${expected}`);
    }
}

shouldThrow(() => undefined.x, "TypeError: Cannot read properties of undefined (reading 'x')");
shouldThrow(() => { null.x = 1; }, "TypeError: Cannot set properties of null (setting 'x')");
for (const [key, tail] of [["x", " (setting 'x')"], [1.5, " (setting '1.5')"], [Symbol("s"), " (setting 'Symbol(s)')"], [{ toString() { throw 1; } }, ""]])
    shouldThrow(() => { undefined[key] = 1; }, "TypeError: Cannot set properties of undefined" + tail);
shouldThrow(() => { const object = { }; object.method(); }, "TypeError: object.method is not a function");
shouldThrow(() => missing, "ReferenceError: missing is not defined");
shouldThrow(() => { "use strict"; Object.freeze({ x: 1 }).x = 2; }, "TypeError: Cannot assign to read only property 'x' of object '#<Object>'");
shouldThrow(() => { "use strict"; Object.freeze([1, 2, 3])[1] = 9; }, "TypeError: Cannot assign to read only property '1' of object '[object Array]'");
shouldThrow(() => { "use strict"; Object.create(Object.freeze([1, 2, 3]))[1] = 9; }, "TypeError: Cannot assign to read only property '1' of object '[object Object]'");
shouldThrow(() => Object.freeze([1, 2, 3]).push(4), "TypeError: Cannot add property 3, object is not extensible");
shouldThrow(() => Object.freeze([1, 2, 3]).pop(), "TypeError: Cannot delete property '2' of [object Array]");
shouldThrow(() => Object.freeze([1, 2, 3]).unshift(), "TypeError: Cannot assign to read only property 'length' of object '[object Array]'");
shouldThrow(() => Object.freeze([]).pop(), "TypeError: Cannot assign to read only property 'length' of object '[object Array]'");
shouldThrow(() => Object.freeze([1, 2, 3]).reverse(), "TypeError: Cannot assign to read only property '0' of object '[object Array]'");
shouldThrow(() => new Array(-1), "RangeError: Invalid array length");
shouldThrow(() => new RegExp("x", "x"), "SyntaxError: Invalid flags supplied to RegExp constructor 'x'");
shouldThrow(() => JSON.parse("{"), "SyntaxError: Expected property name or '}' in JSON at position 1 (line 1 column 2)");
shouldThrow(() => eval("a b"), "SyntaxError: Unexpected identifier 'b'");
shouldThrow(function recurse() { recurse(); return 1; }, "RangeError: Maximum call stack size exceeded", 1);

// A placeholder at the start, at the end or at both, with 8-bit and 16-bit text in it.
shouldThrow(() => [].sort(1), "TypeError: The comparison function must be either a function or undefined: 1");
shouldThrow(() => 1n + 1, "TypeError: Cannot mix BigInt and other types, use explicit conversions");
shouldThrow(() => eval("({ }).日()"), "TypeError: (intermediate value).日 is not a function");
shouldThrow(() => eval("日"), "ReferenceError: 日 is not defined");
shouldThrow(() => eval("日; let 日"), "ReferenceError: Cannot access '日' before initialization");
shouldThrow(() => eval("const 日"), "SyntaxError: Missing initializer in const declaration");
shouldThrow(() => Map.prototype.get.call("日"), "TypeError: Method Map.prototype.get called on incompatible receiver 日");
shouldThrow(() => new RegExp("(日"), "SyntaxError: Invalid regular expression: /(日/: Unterminated group");

for (const [source, expected] of [
    ["const { a } = null", "Cannot destructure property 'a' of 'null' as it is null."],
    ["const { a } = undefined", "Cannot destructure property 'a' of 'undefined' as it is undefined."],
    ["let x = null; const { a } = x", "Cannot destructure property 'a' of 'x' as it is null."],
    ["let x; const { a } = x", "Cannot destructure property 'a' of 'x' as it is undefined."],
    ["const o = { p: { q: null } }; let a; ({ a } = o.p.q)", "Cannot destructure property 'a' of 'o.p.q' as it is null."],
    ["const { a } = this.missing", "Cannot destructure property 'a' of 'this.missing' as it is undefined."],
    ["const o = { }; const { a } = o?.p", "Cannot destructure property 'a' of '(intermediate value)' as it is undefined."],
    ["(({ a }) => a)(null)", "Cannot destructure property 'a' of 'object null' as it is null."],
    ["(({ a }) => a)()", "Cannot destructure property 'a' of 'undefined' as it is undefined."],
    ["const { a: { b } } = { a: null }", "Cannot read properties of null (reading 'b')"],
    ["const [{ a }] = [null]", "Cannot read properties of null (reading 'a')"],
    ["const { } = null", "Cannot destructure 'null' as it is null."],
    ["const { ...rest } = undefined", "Cannot destructure 'undefined' as it is undefined."],
    // What the message cannot know, it leaves out.
    ["for (const x of { [Symbol.iterator]: () => ({ next: () => 1 }) });", "Iterator result interface is not an object."],
    ["function F() { }; F.prototype = 1; ({ }) instanceof F", "instanceof called on an object with an invalid prototype property."],
])
    shouldThrow(new Function(source), "TypeError: " + expected);

// The callback is inlined in the builtin, and throws from an operation.
{
    const messages = new Set;
    const create = value => { try { Object.create(value); } catch (error) { messages.add(error.message); } };
    noInline(Array.prototype.forEach);
    const values = [{ }, null, 1];
    for (let i = 0; i < testLoopCount; ++i)
        values.forEach(create);
    messages.delete("Object prototype may only be an Object or null: 1");
    messages.delete("Object prototype may only be an Object or null.");
    if (messages.size)
        throw new Error(`bad error: ${[...messages]}`);
}

// A value that reads like a message of the engine is still a value.
function messageOf(func) {
    try {
        func();
    } catch (error) {
        return error.message;
    }
}
const engineMessages = ["a is not a constructor (evaluating 'new a')", "a is not a function. (In 'a()', 'a' is 1)", "a is not an Object. (evaluating 'b in a')", "a.prototype.b requires that |this| not be null or undefined"];
for (const text of engineMessages) {
    shouldThrow(() => undefined[text], `TypeError: Cannot read properties of undefined (reading '${text}')`);
    shouldThrow(() => new text, "TypeError: text is not a constructor");
    shouldThrow(() => text(), "TypeError: text is not a function");
    shouldThrow(() => { "use strict"; text[text] = 1; }, `TypeError: Cannot create property '${text}' on string '${text}'`);
    shouldThrow(() => new Intl.DateTimeFormat("en", { timeZone: text }), `RangeError: Invalid time zone specified: ${text}`, 1);
    shouldThrow(() => new RegExp(`[${text}`), `SyntaxError: Invalid regular expression: /[${text}/: Unterminated character class`);

    const long = text.repeat(2000);
    for (const func of [() => undefined[long], () => new Intl.DateTimeFormat("en", { timeZone: long }), () => new RegExp(`[${long}`)]) {
        if (!messageOf(func).includes(long))
            throw new Error(`bad message of ${func}`);
    }
}
shouldThrow(() => [[[[[[[[[[1]]]]]]]]]](), "TypeError: [[[[[[[[(intermediate value)]]]]]]]] is not a function");
