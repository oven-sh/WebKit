//@ requireOptions("--useDecimal=1", "--useDecimalOperators=1", "--useConcurrentJIT=0", "--useFTLJIT=0")
//@ runDefault
//@ run("optimized-bytecode", "--useBytecodeOptimizer=1")
// What stands ahead of an operator for Decimals neither keeps a function of numbers from being inlined nor delays its compilation.

new Decimal(1);

function callsUntilOptimized(body) {
    const f = Function("a", "b", body);
    noInline(f);
    let calls = 0;
    while (!numberOfDFGCompiles(f) && calls < testLoopCount)
        f(++calls, 2);
    return calls;
}

function isInlined(body) {
    const callee = Function("a", "b", "isOptimized", `${body}; return isOptimized();`);
    // Functions of one text share their profiles.
    const caller = Function("callee", `return (a, b) => callee(a, b, $vm.dfgTrue); // ${body}`)(callee);
    noInline(caller);
    // Only the caller is asked for, so the callee runs optimized where it is a part of that.
    for (let i = 1; i < testLoopCount; ++i) {
        const isOptimized = caller(i, 2);
        if (numberOfDFGCompiles(callee))
            return false;
        if (isOptimized)
            return true;
        optimizeNextInvocation(caller);
    }
    return false;
}

let texts = 0;
// The profile of an argument has the last of them, so it matters whose turn it is when the function is compiled.
function compilations(body, ...operands) {
    return Math.max(...[1, 3].map(callsInTurn => {
        const f = Function("a", "b", `${body}; // ${++texts}`);
        noInline(f);
        for (let i = 0; i < testLoopCount * 5; ++i)
            f(...operands[i < testLoopCount / 2 ? 0 : (i / callsInTurn | 0) % operands.length]);
        return numberOfDFGCompiles(f);
    }));
}

if ($vm.useDFGJIT()) {
    const d = new Decimal(1);
    const other = new Intl.Locale("en");
    const mixed = [...Array(25).fill(1), ...Array(24).fill("1"), other].map(value => [[value, null]]);
    for (const [most, body, ...operands] of [
        // The sum is known to be cut off, so it may overflow.
        [1, "return a + b | 0", [1, 2], [0x7fffffff, 0x7fffffff]],
        [1, "const x = a | 0, y = b | 0, sum = x + y; return sum + x | 0", [1, 2], [0x7fffffff, 0x7fffffff]],
        [1, "return a * b", [1, 0.5], [1.5, 0.5]],
        [1, "return a == b", [d, undefined]],
        [1, "return a == b", [null, d]],
        [1, "return a == b", [d, { }]],
        [1, "return a == b", [new Error, new Error]],
        [1, "return a == b", [new WeakRef(d), new WeakRef(d)]],
        [1, "return a + b", [new Error, "text"]],
        // No check fails for ever.
        [2, "return a + b", [1, 2], [d, d]],
        [2, "return a + b", [1, 2], ["a", "b"]],
        [2, "return a * b", [1, 2], ["3", "4"]],
        [2, "return b * a", [1, 2], ["3", "4"]],
        [2, "return a < b", [1, 2], [{ }, { }]],
        [2, "return a + b", [1, 2], ["a", other]],
        [2, "let result; for (let i = 0; i < 1; ++i) result = a[i] < i; return result", ...mixed],
        [2, "return a[0] < a.length", ...mixed],
        [2, "return a[1] < a[0]", ...mixed],
        [2, "const last = a.length - 1; return a[0] < last", ...mixed],
        [3, "return a.x + a.y", [{ x: d, y: d }], [{ x: 1, y: 2 }]],
        [3, "return a.x % a.y", [{ x: d, y: d }], [{ x: 1, y: 2 }]],
        [4, "return a + b", [d, d], [1, 2]], // Each argument can take one, as in other code.
        [4, "return a % b", [d, d], [1, 2]],
        [2, "return -a", [d, d], [new Date, 2]],
        [2, "return a == b", [{ }, { }], [d, d]],
        [3, "return a == b", [new Error, new Error], [d, new Error]],
        [3, "return a == b", [d, null], [null, d]],
        [3, "return typeof a === 'number' ? -a : b", [d, 0], [1, 0]],
        // Nor does each operator ask for a compilation of its own.
        [3, `if (typeof a !== "number") return; ${"a++, a--, a = -a; ".repeat(4)}`, [new Error, 0], [1, 0]],
        [4, `${"a++, --b, a = a / b, a = a % b; ".repeat(4)}`, [d, new Decimal(9)], [2, 9]],
        [3, `let { x, y } = a; ${"x++, --y, x = x / y, x = x % y; ".repeat(4)}`, [{ x: d, y: new Decimal(9) }], [{ x: 2, y: 9 }]],
        [3, `return ${"(a == b) + ".repeat(8)}1`, [null, other], [other, other]],
        [4, `return ${"(a == b) + (b == a) + ".repeat(4)}1`, [null, other], [other, null], [other, other]],
        [3, `return ${"(a == b) + ".repeat(8)}1`, [d, other]],
        [2, `return ${"(a.x == b.x) + ".repeat(8)}1`, [{ x: d }, { x: { } }], [{ x: { } }, { x: d }]],
        [2, "return a.x == b.x", ...Array(49).fill([{ x: { } }, { x: null }]), [{ x: other }, { x: null }]],
        [2, "return a < b", [d, d], ...Array(48).fill([d, d]), [new Number(1), new Number(2)]],
        // The interpreter has seen the multiplication.
        [1, "const x = (a.flag = !a.flag) ? 2 : b; return typeof x === 'number' ? x * x : x", [{ flag: false }, other]],
    ]) {
        const count = compilations(body, ...operands);
        if (!count || count > most)
            throw new Error(`${body}: ${count} compilations`);
    }

    // Nor each function that is inlined.
    for (const [most, ...operands] of [[3, [d, other]], [2, [d, { }], [{ }, d]]]) {
        const names = ["h1", "h2", "h3", "h4", "h5", "h6"];
        for (const name of names)
            noDFG(globalThis[name + most] = Function("a", "b", `return a.x == b.x; // ${++texts}`));
        const count = compilations(`return ${names.map(name => `${name}${most}(a, b)`).join(" + ")}`, ...operands.map(pair => pair.map(x => ({ x }))));
        if (!count || count > most)
            throw new Error(`inlined: ${count} compilations`);
    }

    // The bitwise operators take no Decimals.
    const usual = callsUntilOptimized("return a | (b ^ a) & b;");
    if (usual > testLoopCount / 2)
        throw new Error("not optimized");
    for (const body of ["return a + b", "return -a", "if (a) return a * b; return a - b", "if (!a) return a + b; if (!b) return a - b; a = a / b; return [a]"]) {
        if (callsUntilOptimized(body) > usual * 1.5)
            throw new Error(`${body}: optimized late`);
    }
    for (const body of ["a = a + (b - a) * b", "a = a / b % b - a", "a++, --b, a = -a", "a = a < b, b = a == b, a = a >= b", "a = a * a * a * a"]) {
        const calls = callsUntilOptimized(body);
        if (calls > usual * 1.5)
            throw new Error(`${body}: optimized after ${calls} calls, for ${usual}`);
        if (!isInlined(body))
            throw new Error(`${body}: not inlined`);
    }
}
