//@ slow!
//@ requireOptions("--useDecimal=1", "--thresholdForFTLOptimizeAfterWarmUp=1000")

load("./resources/decimal-holders.js", "caller relative");

const first = ["start"], loop = ["index", "each"];

// What an object holds that is stored where the last one was.
for (const turn of [
    "const sum = t.sum.add(x); t = { sum, other: sum }; if (now) last = t.other;",
    "t = { sum: t.sum.add(x), other: t.sum };",
    "t = { sum: t.other, other: t.sum.add(x) };",
    "if (now) t = { sum: t.sum, other: t.other.add(x) }; else t = { sum: t.sum.add(x), other: t.other };",
    "if (now) t = { sum: t.other, other: t.sum }; else t = { sum: t.sum.add(x), other: t.other };",
    "if (now) t = { sum: x, other: t.sum }; else t = { sum: t.sum.add(x), other: t.other };",
    "if (now) t = { other: t.other, sum: t.sum.add(x) }; else t = { sum: t.sum.add(x), other: t.other };",
    "if (now) { last = t; t = { sum: t.sum, other: one }; } else t = { sum: t.sum.add(x), other: t.other };",
    "if (now) box.spare.t = { sum: t.sum, other: one }; t = { sum: t.sum.add(x), other: t.other };",
    "const sum = t.sum.add(x); t = { sum, other: one }; box.spare.t = { sum, other: ten }; if (now) last = box.spare.t;",
    "const sum = t.sum.add(x); alias.sum = sum; t = { sum, other: one };",
    "t = { sum: t.sum.add(x), other: t };",
    "const next = { sum: t.sum.add(x), other: null }; next.other = next; t = next;",
    "t = { sum: t.sum.add(x), other: t.other.add(now ? 1 : x) };",
    "t = { sum: t.sum.add(x), other: one, a: i, b: i, c: i, d: i, e: i, f: i, g: i };",
    "const next = { sum: t.sum.add(x), other: one }; next.a = next.b = next.c = next.d = next.e = next.f = next.g = i; t = next;",
    "const next = { sum: t.sum.add(x) }; if (now) next.other = one; else next.more = ten; t = next;",
    "if (now) t = { sum: one, other: t.sum, more: x.add(one) }; else t = { sum: t.sum.add(x), other: t.other, more: one };",
    "const next = { sum: t.sum.add(x), other: one }; if (now) { next.more = one; box.spare.t = next; } else t = next;",
])
    test(turn, { first, place: "field", kind: ["record"], collects: true });
test("box.spare.t = now ? t.add(one) : t; t = t.add(x);", { first: ["one"], place: "field", kind: ["record"] });

// It is in a variable as well.
for (const turn of ["if (now) box.spare.t = t; t = NEXT;", "t = NEXT; if (now) box.spare.t = t;", "if (now) t = NEXT; else box.spare.t = t;"])
    test(turn, { kind: ["pair", "money", "nested"], ahead: "start.SUM;" });

// What has only been something else so far.
test("const found = other.t; t = NEXT; count += found.length; last = found;", { first, place: "path", kind: ["pair", "money"], ahead: "box.spare.t = []; const other = start === alias ? box.inner : box.spare;" });

// The place is another one.
for (const turn of [
    "if (now) box.inner = { t: t }; t = NEXT;",
    "t = NEXT; if (now) box.inner = box.spare;",
    "if (now) box.inner = box.spare; t = NEXT;",
    "const inner = box.inner; if (now) { box.inner = box.spare; box.spare = inner; } inner.t = NEXT;",
    "const inner = box.inner; if (now) call(box => { [box.inner, box.spare] = [box.spare, box.inner]; }, box); inner.t = NEXT;",
    "if (now) call(box => { [box.inner, box.spare] = [box.spare, box.inner]; }, box); t = NEXT;",
    "const inner = now ? box.spare : box.inner; inner.t = NEXT;",
])
    test(turn, { first, loop, place: "path", kind: ["pair", "money"] });
test("t = NEXT; if (now) box.inner = box.spare;", { first, loop: ["each"], place: "path", kind: ["pair"], ahead: "if (mask & 2 || list.length & 1) box = { more: 1, ...box };" });
for (const next of ["t.add(x)", "{ add(x) { return this.sum.add(x); }, sum: t.add(x) }"]) {
    test(`const inner = box.inner; if (now) { box.inner = box.spare; box.spare = inner; } inner.t = ${next};`, { first: ["one"], loop, place: "path", kind: ["record"], ahead: "box.spare.t = ten;" });
    test(`box.first.first = { first: box.first, sum: box.first.sum.add(x) }; box.first = box.first.first; t = ${next};`, { first: ["one"], place: "path", kind: ["record"], ahead: "box.first = { first: null, sum: one };", behind: "last = box.first; box.first = null;" });
}
