// test(helper, call, expected, late, other): the value of call once it is optimized, and then with isLate.
var loop = "for (let i = 0; i < list.length; ++i) x = f(x, list[i]); return x;", folds = `function (list, f, x) { ${loop} }`;

function shouldBe(actual, expected) {
    if (String(actual) !== expected)
        throw new Error(`expected ${expected} but got ${String(actual)}`);
}

const one = new Decimal(1), ten = new Decimal(10), list = [one, one, one];
const subtract = (a, b) => a.subtract(b), others = Array.from({ length: 12 }, (_, i) => Function(`return ${i}`));
function share(call) {
    for (let i = 0; i < testLoopCount / 10; ++i)
        call(others[i % others.length]);
}
share(f => [list.reduce(f, 0), list.forEach(f)]);

let texts = 0; // Functions of one text share their profiles.
function test(helper, call, expected, late = expected, other) {
    const help = Function("subtract", `return ${helper}`)(subtract);
    if (helper === folds)
        share(f => help(list, f, 0));
    const run = Function("help", "subtract", "other", `const add = (a, b) => a.add(b); return function (list, x, isLate) { return ${call}; }; // ${helper} ${++texts}`)(help, subtract, other);
    noInline(run);
    for (let i = 0; i < testLoopCount / 10; ++i)
        run(list, ten, false);
    shouldBe(run(list, ten, false), expected);
    shouldBe(run(list, ten, true), late);
}
