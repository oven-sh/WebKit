//@ requireOptions("--useDecimal=1", "--useDecimalOperators=1")
//@ defaultRun
//@ run("optimized-bytecode", "--useBytecodeOptimizer=1", "--useConcurrentJIT=0")
//@ runFTLNoCJIT("--useBytecodeOptimizer=1")
//@ run("calls", "--maximumFunctionForCallInlineCandidateBytecodeCostForDFG=0", "--useFTLJIT=0", "--useConcurrentJIT=0")
// What the code behind the exit of an operator needs.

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

// Operands of several kinds.
const other = new Intl.Locale("en");
for (const first of [[[1, 2], ["x", "y"]], [[null, other], [other, null]], [[null, other], [other, other]], [[other, other], [other, 1]], [[{ }, other], [1, other]], [[other, { }], [other, 1]], [[1, 2], [d("1"), d("2")]]]) {
    shouldBe(optimized("return a == b", ...first)(d("1.0"), d("1")), "true", "equal values");
    shouldBe(optimized("return typeof a === 'object' && a instanceof Intl.Locale ? 0 : -a", ...first)(d("1"), 0), "-1m", "a negation");
}

shouldBe(optimized("const c = a + b; return c", [d("1"), d("2")])(new (createGlobalObject().Decimal)(1), d("2")), "3m", "another realm");

// The optimizer of bytecode can have the test for an object read another register than the operator.
for (const [operator, expected] of [["x == y", "true"], ["x + y", "2m"]]) {
    const f = Function("o", "y", "c", `var { x = String() } = o; if (c) y = 2; return ${operator};`);
    noInline(f);
    for (let i = 0; i < testLoopCount / 4; ++i)
        f({ x: i & 2 ? 3 : i & 4 ? undefined : "s" }, i & 8 ? 4 : "t", i & 1);
    shouldBe(f({ x: d("1") }, d("1"), 0), expected, operator);
}

// And the operator one that nothing ahead of it reads.
{
    const f = Function("o", "y", "c", "var { x = String() } = o; if (c) y = o.x; var sum = x + y; return sum;");
    noInline(f);
    for (let i = 0; i < testLoopCount / 4; ++i)
        f({ x: d("1") }, d("2"), i & 1);
    shouldBe(f({ x: new Number(3) }, new Number(4), 0), "7", "x + y");
}

// And one half return what the other does not read.
for (const [body, usual, last, expected] of [
    ["var x = o.a, old = x; if (c) call(); x = x + o.b; return old;", box(d("1"), d("1")), box(new Number(7), new Number(1)), "7"],
    ["var five = 5; if (c) call(); o.a < o.b; return five;", box(d("1"), d("1")), box(new Number(7), new Number(1)), "5"],
    ["var x = String(c), y = x; call(x); if (c) call(); x = o.a + o.b; return y;", box(1, 2), box(d("1"), d("1")), "0"],
]) {
    const f = Function("o", "c", "call", body);
    noInline(f);
    for (let i = 0; i < testLoopCount / 4; ++i)
        f(usual, i & 1, box);
    shouldBe(f(last, 0, box), expected, body);
}

// Beside a Number a hole is as good as NaN, but not beside what a Decimal can be made to answer.
Decimal.prototype[Symbol.toPrimitive] = function () { return this.toString(); };
for (const [operator, expected] of [["o.a - o.b", "1.5"], ["o.a * o.b", "1"], ["-o.a", "-2"]]) {
    const f = Function("list", "index", "o", `return list[index] + (${operator});`);
    noInline(f);
    const list = [0.5, 1.5, 2.5].slice();
    delete list[1];
    for (let i = 0; i < testLoopCount / 2; ++i)
        f(list, 0, box(2, 3));
    shouldBe(f(list, 1, box(d("2"), d("0.5"))), `undefined${expected}`, operator);
}
