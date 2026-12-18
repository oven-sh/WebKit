//@ requireOptions("--useDecimal=1")
// Optimized code with Decimals tests in its own way for a hole and for the end of a list.

const one = new Decimal(1), make = () => [one, one, one], emptied = () => Object.assign(make(), { length: 0 });
let texts = 0; // Functions of one text share their profiles.
function test(body, usual, expected, late, lateExpected) {
    const run = Function("one", `return function (list, isLate) { let total = one, turns = 0; ${body}; return String(total) + "/" + turns; }; // ${++texts}`)(one);
    noInline(run);
    for (let i = 0; i < testLoopCount; ++i) {
        if (run(usual(), false) !== expected)
            throw new Error(`${body}: ${run(usual(), false)}`);
    }
    const result = run(late(), true);
    if (result !== lateExpected)
        throw new Error(`${body}; ${late}: ${result}`);
}

const sum = "{ total = total.add(x ?? total); ++turns; }", values = () => make().values();
const usedUp = method => () => { const list = make(), iterator = list[method](); [...iterator]; list.push(one); return iterator; };
test(`for (const x of list) ${sum}`, make, "4/3", emptied, "1/0");
test(`for (const x of list) ${sum}`, make, "4/3", () => [one, , one], "5/3");
test(`for (const x of list) ${sum}`, values, "4/3", usedUp("values"), "1/0");
test("for (const i of list) { total = total.add(one); ++turns; }", () => make().keys(), "4/3", usedUp("keys"), "1/0");
test(`for (const x of list) ${sum} for (const x of list) ${sum}`, values, "4/3", values, "4/3");
test(`for (const [i, x] of list) ${sum}`, () => make().entries(), "4/3", () => emptied().entries(), "1/0");
for (const [length, expected] of [[1, "2/1"], [0, "2/1"], [5, "6/5"]]) {
    for (const from of ["list", "list.keys()"])
        test(`for (const x of ${from}) { if (++turns > 9) break; list.length = isLate ? ${length} : 3; total = total.add(one); }`, make, "4/3", make, expected);
}
test(`const [x, y = total] = list; ${sum} total = total.add(y)`, make, "3/1", emptied, "3/1");

// Where two kinds of storage meet, the length is read by its name.
let made = 0;
const ofEitherKind = make => () => { const list = make(); if (++made & 1) $vm.ensureArrayStorage(list); return list; };
test(`for (const x of list) ${sum}`, ofEitherKind(make), "4/3", ofEitherKind(emptied), "1/0");
for (const method of ["values", "keys", "entries"])
    test("for (const x of list) { if (++turns > 9) break; total = total.add(one); }", () => ofEitherKind(make)()[method](), "4/3", () => Array.prototype[method].call({ length: -1 }), "1/0");

// The same test, written by the program.
for (const isAtEnd of ["(i === -1) | (i >= list.length)", "(i >= list.length) | (i === -1)"])
    test(`const i = isLate ? -2 : 0; total = total.add(one); turns = ${isAtEnd}`, make, "2/0", make, "2/0");

test(`for (let i = 0; i < list.length; ++i) { const x = list[i]; ${sum} }`, make, "4/3", () => [, one, , ], "6/3");
test(`list.forEach(x => ${sum})`, make, "4/3", () => [, one, , ], "2/1");
test("total = list.reduce((a, b) => a.add(b), total); turns = String(list[1])", make, "4/1", () => [one, , one], "3/undefined");
