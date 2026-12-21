//@ requireOptions("--useDecimal=1", "--useDecimalOperators=1")
//@ slow!
//@ defaultRun
//@ run("optimized-bytecode", "--useBytecodeOptimizer=1", "--useConcurrentJIT=0")
//@ runFTLNoCJIT("--useBytecodeOptimizer=1")
//@ run("calls", "--maximumFunctionForCallInlineCandidateBytecodeCostForDFG=0", "--useFTLJIT=0", "--useConcurrentJIT=0")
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
for (const [body, ...expected] of [
    ["return a + b", "3", "4", "3.75m", "xy", "12", "9", "12"],
    ["a -= b; return a", "-1", "-1", "-0.75m", "NaN", "-2", "5", "4"],
    ["const c = a * b; return c", "2", "3.75", "3.375m", "NaN", "35", "14", "32"],
    ["const c = a % b; return c", "1", "1.5", "1.5m", "NaN", "5", "1", "0"],
    ["if (a >= b) return 'no less'; return 'less'", "less", "less", "less", "less", "less", "no less", "no less"],
    ["return a == b", "false", "false", "false", "false", "false", "false", "false"],
    ["return -a", "-1", "-1.5", "-1.5m", "NaN", "-5", "-7", "-8"],
    ["const old = a--; return old", "1", "1.5", "1.5m", "NaN", "5", "7", "8"],
]) {
    for (const first of kinds)
        kinds.forEach((second, index) => first === second || shouldBe(optimized(body, first)(...second), expected[index], body));
}

for (const first of kinds) {
    shouldBe(optimized("return a == b", first)(d("1.0"), d("1")), "true", "equal values");
    for (const second of [[d("1"), 1], [1, d("1")], [d("1"), { }], [new Number(1), d("1")]])
        shouldBe(optimized("try { return a + b; } catch (e) { return e.name; }", first)(...second), "TypeError", "a Decimal and something else");
}
