function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error(`expected ${expected} but got ${actual}`);
}

{
    let a = 0, other;
    (() => { for ({ a } of [{ a: 1 }]); })();
    shouldBe(a, 1);
    (() => { for ({ length: other, a } in { key: 0 }); })();
    shouldBe(a, undefined);
}

function afterDefaultValue() {
    let a = 0, other;
    (() => { ({ other = 1, a } = { a: 2 }); })();
    return a;
}
shouldBe(afterDefaultValue(), 2);

function inArray() {
    let a = 0, other;
    (function () { [{ other = 1 }, { a }] = [{ }, { a: 3 }]; })();
    return a;
}
shouldBe(inArray(), 3);

function nested() {
    let a = 0, other;
    (function () { ({ other = 1, inner: { a } } = { inner: { a: 4 } }); })();
    return a;
}
shouldBe(nested(), 4);

function argumentsWithDefaultValue() {
    ({ arguments = { length: 5 } } = { });
    return arguments.length;
}
shouldBe(argumentsWithDefaultValue(), 5);

function argumentsInForOf() {
    for ({ arguments } of [{ arguments: { length: 6 } }]);
    return arguments.length;
}
shouldBe(argumentsInForOf(), 6);

function argumentsInArrowFunction() {
    (() => { for ({ arguments } of [{ arguments: { length: 7 } }]); })();
    return arguments.length;
}
shouldBe(argumentsInArrowFunction(), 7);

// The name of a method is no use of a variable.
class Fields {
    field = () => { for ({ arguments() { } }.x of [0]); return 8; };
}
shouldBe(new Fields().field(), 8);

function methodNamedEval(parameter) {
    for ({ eval() { } }.x of [0]);
    [{ eval() { } }.x] = [0];
    return parameter;
}
shouldBe(methodNamedEval(9), 9);

const sizeOfBytecode = name => bytecodeCacheFor(`function f(a, b) { for ({ ${name}() { } }.x of [0]); return () => a; }`, "program").length;
shouldBe(sizeOfBytecode("eval"), sizeOfBytecode("name"));
shouldBe(sizeOfBytecode("arguments"), sizeOfBytecode("something"));

shouldBe("a" in globalThis, false);
