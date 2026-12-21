//@ requireOptions("--useDecimal=1")

// A value that only some ways let something see gets its object on those ways, and has the same one under each of its names.

function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error(`expected ${String(expected)} but got ${String(actual)}`);
}

const D = text => new Decimal(text);
const amounts = ["0.25", "0.75", "1.5", "2.5"].map(D);
// With the shape of an array that has a string in it.
const ones = ["", 1, 1, 1].with(0, 1);
const names = list => {
    let ids = new Map;
    return list.map(value => {
        if (!ids.has(value))
            ids.set(value, ids.size);
        return ids.get(value) + ":" + String(value);
    }).join(" ");
};
function keep(list, value) { list.push(value); }
noInline(keep);

// The body sees total, x, i, mask, seen and leave(), which is an exit in the turn whose number is a string.
function test(body, cases, exits) {
    const make = copy => Function("keep", `return function(list, mask, numbers) { // ${copy}
        let seen = [], total = new Decimal(0), other = total, sum = 0;
        for (let i = 0; i < list.length; i++) { const x = list[i]; ${body.replaceAll("leave()", "sum += numbers[i]")} }
        seen.push(total);
        return seen;
    }`)(keep);
    for (const [mask, at, expected] of exits) {
        // One that has seen a string does not leave for the next.
        const f = make(mask + "," + at);
        noInline(f);
        for (let i = 0; i < testLoopCount / 2; i++)
            f(amounts, cases[i % cases.length][0], ones);
        for (const [mask, expected] of cases)
            shouldBe(names(f(amounts, mask, ones)), expected);
        shouldBe(names(f(amounts, mask, ones.with(at, "1"))), expected);
    }
}

// Under two names.
test("total = total.add(x); const alias = total; if (mask >> i & 1) keep(seen, alias); leave(); if (i == 3) seen.push(alias === total, alias);",
    [[0, "0:true 1:5 1:5"], [8, "0:5 1:true 0:5 0:5"]], [[0, 3, "0:true 1:5 1:5"], [8, 3, "0:5 1:true 0:5 0:5"]]);

test("total = total.add(x); if (mask >> i & 1) other = total; leave(); if (i == 3) seen.push(other);",
    [[0, "0:0 1:5"], [8, "0:5 0:5"], [2, "0:1 1:5"]], [[8, 3, "0:5 0:5"], [4, 2, "0:2.5 1:5"], [4, 3, "0:2.5 1:5"]]);

test("const before = total; if (mask >> i & 1) keep(seen, before); total = total.add(x); leave(); if (mask >> i & 16) keep(seen, before);",
    [[0, "0:5"], [0x44, "0:1 0:1 1:5"], [0x40, "0:1 1:5"]], [[0x44, 2, "0:1 0:1 1:5"], [0x40, 2, "0:1 1:5"]]);

// It goes no further than the turn.
test("const twice = x.add(x); if (mask >> i & 1) keep(seen, twice); leave(); total = total.add(twice); if (mask >> i & 16) keep(seen, twice);",
    [[0, "0:10"], [0x22, "0:1.5 0:1.5 1:10"], [0x10, "0:0.5 1:10"]], [[0x22, 1, "0:1.5 0:1.5 1:10"], [0x20, 1, "0:1.5 1:10"]]);

test("total = total.add(x); seen.push(mask >> i & 1 ? total : 0); leave();",
    [[0, "0:0 0:0 0:0 0:0 1:5"], [10, "0:0 1:1 0:0 2:5 2:5"]], [[8, 3, "0:0 0:0 0:0 1:5 1:5"]]);

// In a frame that is inlined.
test("total = ((a, b) => { const t = a.add(b); if (mask >> i & 1) keep(seen, t); leave(); return t; })(total, x);",
    [[0, "0:5"], [8, "0:5 0:5"], [2, "0:1 1:5"]], [[8, 3, "0:5 0:5"], [0, 3, "0:5"]]);

test("total = (function(t) { 'use strict'; if (mask >> i & 1) keep(seen, t); leave(); return arguments[0] === t ? arguments[0] : null; })(total.add(x));",
    [[0, "0:5"], [8, "0:5 0:5"], [2, "0:1 1:5"]], [[8, 3, "0:5 0:5"], [0, 3, "0:5"]]);

// What sees it throws, or changes it.
{
    function refuse(seen, value, at) { seen.push(value); if (at) throw new Error; }
    noInline(refuse);
    globalThis.refuse = refuse;
    test("total = total.add(x); try { if (mask >> i & 1) refuse(seen, total, mask >> i & 16); leave(); } catch { seen.push(total); }",
        [[0, "0:5"], [0x02, "0:1 1:5"], [0x22, "0:1 0:1 1:5"], [0x88, "0:5 0:5 0:5"]], [[0x08, 3, "0:5 0:5"]]);
}

// This is last: from here on a Decimal may have properties.
{
    function change(value, now) { if (now) value.add = () => D("42"); }
    noInline(change);
    const f = (list, mask) => { let total = new Decimal(0); for (let i = 0; i < list.length; i++) { total = total.add(list[i]); if (mask >> i & 1) change(total, mask >> i & 16); } return total.toString(); };
    noInline(f);
    for (let i = 0; i < testLoopCount; i++)
        shouldBe(f(amounts, i & 15), "5");
    shouldBe(f(amounts, 0x22), "44.5");
    for (let i = 0; i < testLoopCount; i++)
        shouldBe(f(amounts, i & 15), "5");
    shouldBe(f(amounts, 0x44), "42");
}
