//@ requireOptions("--useDecimal=1")

// A value that only some ways let something see gets its object on those ways, and has the same one from there on.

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

test("total = total.add(x); if (mask >> i & 1) keep(seen, total); leave();",
    [[0, "0:5"], [8, "0:5 0:5"], [10, "0:1 1:5 1:5"], [15, "0:0.25 1:1 2:2.5 3:5 3:5"]], [[8, 3, "0:5 0:5"], [0, 3, "0:5"], [2, 1, "0:1 1:5"]]);

test("if (mask >> i & 1) keep(seen, total); leave(); if (i < 2) total = total.add(x);",
    [[0, "0:1"], [12, "0:1 0:1 0:1"], [5, "0:0 1:1 1:1"], [2, "0:0.25 1:1"]], [[4, 2, "0:1 0:1"], [4, 3, "0:1 0:1"], [8, 2, "0:1 0:1"]]);

// Twice in a turn.
test("total = total.add(x); if (mask >> i & 1) keep(seen, total); leave(); if (mask >> i & 16) keep(seen, total);",
    [[0, "0:5"], [0x22, "0:1 0:1 1:5"], [0x80, "0:5 0:5"], [0x88, "0:5 0:5 0:5"], [0x12, "0:0.25 1:1 2:5"]], [[0x22, 1, "0:1 0:1 1:5"], [0x20, 1, "0:1 1:5"]]);

test("total = total.add(x); if (mask >> i & 1) { if (mask >> i & 16) keep(seen, total); leave(); keep(seen, total); } else if (mask >> i & 16) seen.push(total);",
    [[0, "0:5"], [0x22, "0:1 0:1 1:5"], [0x08, "0:5 0:5"], [0x80, "0:5 0:5"]], [[0x22, 1, "0:1 0:1 1:5"], [0x02, 1, "0:1 1:5"]]);

test("total = total.add(x); switch (mask >> 2 * i & 3) { case 1: keep(seen, total); case 2: keep(seen, total); break; case 3: leave(); } leave();",
    [[0, "0:5"], [0x04, "0:1 0:1 1:5"], [0x80, "0:5 0:5"], [0xc9, "0:0.25 0:0.25 1:1 2:5"]], [[0x40, 3, "0:5 0:5 0:5"], [0xc0, 3, "0:5"]]);

// On both ways.
test("total = total.add(x); if (mask >> i & 1) keep(seen, total); else seen.push(total); leave();",
    [[0, "0:0.25 1:1 2:2.5 3:5 3:5"], [5, "0:0.25 1:1 2:2.5 3:5 3:5"]], [[8, 3, "0:0.25 1:1 2:2.5 3:5 3:5"]]);

// In a loop inside.
test("total = total.add(x); if (mask >> i & 1) { for (let j = 0; j < i; j++) keep(seen, total); } leave();",
    [[0, "0:5"], [1, "0:5"], [4, "0:2.5 0:2.5 1:5"], [8, "0:5 0:5 0:5 0:5"]], [[8, 3, "0:5 0:5 0:5 0:5"]]);
