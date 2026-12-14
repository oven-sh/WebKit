//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000")
//@ runDefault
//@ runDefault("--usePolyvariantDevirtualization=0")
// Only in these modes: it is many compilations.
// A callee does not call the function with Decimals that it is given.

load("./resources/decimal-callbacks.js", "caller relative");

for (const f of ["add", "(a, b) => a.add(b)"]) {
    // The parameter gets another value.
    for (const change of ["f = subtract;", "arguments[1] = subtract;", "(() => { f = subtract; })();"])
        test(`function (list, f, x) { ${change} ${loop} }`, `help(list, ${f}, x) && help(list, ${f}, x)`, "7");
    test(`function (list, f, x, isLate) { if (isLate) f = subtract; ${loop} }`, `help(list, ${f}, x, isLate)`, "13", "7");
    test(`function (list, f, x) { for (let i = 0; i < list.length; ++i) { x = f(x, list[i]); f = subtract; } return x; }`, `help(list, ${f}, x)`, "9");
    test(`function (list, f, x) { "use strict"; arguments[1] = subtract; ${loop} }`, `help(list, ${f}, x)`, "13");
    test(`function (list, g, x, f = subtract) { ${loop} }`, `help(list, ${f}, x)`, "7");
    test(`function (list, x, f, unused) { ${loop} }`, `help(list, x, ${f})`, "13");
    test(`function (list, x, ...rest) { const f = rest[1]; ${loop} }`, `help(list, x, ${f}, subtract)`, "7");
    // It is another one.
    test(`function (list, g, x, f) { ${loop} }`, `help(list, ${f}, x, isLate ? add : subtract)`, "7", "13");
    test(`function (list, f, x, g) { ${loop} }`, `help(list, isLate ? subtract : ${f}, x, add)`, "13", "7");
    test(`function (f, g, x, list) { return f(x, list[0]); }`, `help(isLate ? add : subtract, ${f}, x, list)`, "9", "11");
    test(`function help(list, f, x, g) { "use strict"; return list.length ? help(list.slice(1), g, f(x, list[0]), f) : x; }`, `help(list, ${f}, x, subtract)`, "11");
    test(`function help(list, f, x) { "use strict"; return list.length ? help(list.slice(1), subtract, f(x, list[0])) : x; }`, `help(list, ${f}, x)`, "9");
    test(`function (list, f, x) { return list.reduce(subtract, list.reduce(f, x)); }`, `help(list, ${f}, x)`, "10");
}

// It is no function object.
globalThis.attempt = f => { try { return f(); } catch (error) { return error.name; } };
for (const [other, late] of [[new Proxy(subtract, { }), "7"], [Object, "10"], [subtract.bind(), "7"], ["text", "TypeError"], [1, "TypeError"], [null, "TypeError"], [{ a: 1, b: 1 }, "TypeError"]])
    test(folds, "attempt(() => help(list, isLate ? other : (a, b) => a.add(b), x))", "13", late, other);
