// Code that was optimized for one kind of operands finds out that it has another.

const show = value => value instanceof Decimal ? `${String(value)}m` : String(value);
const d = text => new Decimal(text);
function shouldBe(actual, expected, what) {
    if (show(actual) !== expected)
        throw new Error(`${what}: ${show(actual)}, expected ${expected}`);
}

const box = (a, b) => ({ a, b });
noInline(box);

// Functions of one text share their profiles.
let texts = 0;
function optimized(body, ...operands) {
    const inner = Function("a", "b", `${body}; // ${++texts}`);
    // Arguments are checked on entry, what is loaded where it is used.
    const outer = Function("inner", `return box => inner(box.a, box.b); // ${texts}`)(inner);
    noInline(outer);
    for (let i = 0; i < testLoopCount / 10; ++i)
        outer(box(...operands[i % operands.length]));
    return (a, b) => outer(box(a, b));
}

const kinds = [[1, 2], [1.5, 2.5], [d("1.5"), d("2.25")], ["x", "y"], [{ valueOf: () => 5 }, { valueOf: () => 7 }], [7n, 2n], [new Number(8), new Number(4)]];
function test(body, ...expected) {
    for (const first of kinds)
        kinds.forEach((second, index) => first === second || shouldBe(optimized(body, first)(...second), expected[index], body));
}
