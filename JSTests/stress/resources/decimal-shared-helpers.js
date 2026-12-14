if (!$vm.useFTLJIT())
    quit();

var helpers = {
    fold(list, f, result) { for (let i = 0; i < list.length; ++i) result = f(result, list[i]); return result; },
    foldWithCall(list, f, result) { for (let i = 0; i < list.length; ++i) result = f.call(null, result, list[i]); return result; },
    foldWithMore(list, f, result, unused, parameters) { for (let i = 0; i < list.length; ++i) result = f(result, list[i]); return result; },
    handsOn(list, f, result) { return list.length ? list.reduce(f, result) : result; },
    handsOnWithMore(list, f, result, unused, parameters) { return list.length ? list.reduce(f, result) : result; },
    handsOnLate(list, f, result) { const { other } = list; list.other = 1; list.other = 2; list.other = 3; list.other = 4; list.other = 5; list.other = 6; list.other = 7; list.other = other; return list.reduce(f, result); }, // Too large for the DFG.
    foldAgain(list, f, result) { for (let i = 0; i < list.length; ++i) result = f(result, list[i]); return result; },
    // These do not call what they were given.
    replaces(list, f, result) { f = list.other; for (let i = 0; i < list.length; ++i) result = f(result, list[i]); return result; },
    swaps(list, f, result, i, g) { "use strict"; return i < list.length ? helpers.swaps(list, g, f(result, list[i]), i + 1, f) : result; },
};
const others = Array.from({ length: 12 }, (_, i) => Function("a", "b", `return ${i}`));
// Code that had them as a part of it met another function. That is noted for all callers.
for (const call of ["list.reduce(f, 0)", "list.reduceRight(f, 0)", "list.forEach(f)", "helpers.fold(list, f, 0)"]) {
    const wrapper = Function("helpers", "list", "f", `return ${call}`);
    noInline(wrapper);
    for (const f of others.slice(0, 2)) {
        for (let i = 0; i < testLoopCount; ++i)
            wrapper(helpers, [f, f], f);
    }
}
for (let i = 0; i < testLoopCount / 5; ++i) {
    const f = others[i % others.length], list = Object.assign([f, f], { other: f });
    for (const name of ["reduce", "reduceRight", "forEach"])
        list[name](f, 0);
    for (const name in helpers)
        helpers[name](list, f, 0, 0, f);
}

const x = new Decimal("0.25"), subtract = (a, b) => a.subtract(b), listOf = length => Object.assign(new Array(length).fill(x), { other: subtract });
subtract(x, x);
let texts = 0; // Functions of one text share their profiles.
function make(body) {
    const run = Function("helpers", "subtract", `const add = (a, b) => a.add(b), larger = (a, b) => a.add(b).add(b).subtract(b).add(b).subtract(b).add(b).subtract(b); noFTL(larger); return function (list, x) { ${body.replaceAll("@", "(a, b) => a.add(b)")} }; // ${++texts}`)(helpers, subtract);
    noInline(run);
    return run;
}
