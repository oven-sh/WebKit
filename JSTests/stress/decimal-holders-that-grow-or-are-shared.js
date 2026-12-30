//@ slow!
//@ requireOptions("--useDecimal=1", "--thresholdForFTLOptimizeAfterWarmUp=1000")

load("./resources/decimal-holders.js", "caller relative");

function same(object) { return object; }
noInline(same);
const record = { kind: ["record"] };

// The structure changes on some ways only.
test("if (now) t.more = x; if (i & 1) t = NEXT;", { kind: ["record", "money"] });
test("const next = { sum: t.sum.add(x) }; if (now) next.other = one; t = next;", record);
test("const next = { sum: t.sum.add(x) }; if (now) next.other = one; else next.more = one; t = next;", record);
test("const next = { sum: t.sum.add(x) }; if (!now) next.other = one; count += t.other === one; t = next;", record);

// Two variables have one object.
test("t = { sum: last.sum.add(x), other: t.sum }; last = t;", { ...record, ahead: "last = NEW;" });
test("if (now) last.sum = x; t = { sum: t.sum.add(x), other: one }; last = { sum: last.sum.add(one), other: one };", { ...record, first: ["start"], ahead: "last = alias; start.sum, alias.sum;" });
test("const next = NEXT; if (now) keep(seen, next); t = i & 1 ? next : t; next.SUM = one; count += t.SUM === one;", { kind: ["record", "money"] });
test("const next = NEXT; keep(seen, next); if (now) t = next; next.SUM = one; t = NEXT;", { kind: ["record", "money"] });
test("const holder = { held: t }; if (now) holder.held.SUM = x; t = NEXT;", { first: ["start"], ahead: "start.SUM;" });
test("const holder = { held: t }; if (now) keep(seen, holder); holder.held.SUM = x; t = NEXT;", { first: ["start"], kind: ["record", "nested"], ahead: "start.SUM;" });

test("t = NEXT; [t, last] = [last, t];", { first: ["(last = NEW)", "(last = start)"], kind: ["record", "money", "nested"] });

// The ways meet ahead of the loop, or behind a handler.
test("t = NEXT;", { first: ["mask & 1 ? NEW : start", "mask & 1 ? NEW : NEW"], kind: ["record", "money"] });
test("try { if (i == 3) keep(seen, t); t = NEXT; if (now) call(undefined); } catch { t = start; }", { first: ["start"] });
test("for (const each of [x, one]) { try { t = NEXT; if (now) call(undefined); } catch { t = start; } } keep(seen, t);", { first: ["start"], kind: ["record", "money", "nested"] });
test("try { t = NEXT; t.more = i; } finally { count++; }", { first: ["start"], kind: ["record"] });

// Other calls make no copies, and other values are compared as ever.
test("const made = makers[i & 1](start); count += made.other == one; t = { sum: made.sum.add(t.sum), other: one };", { ...record, ahead: "const makers = [same, object => same(object)];" });
test("const made = same(start); count += i == mask; t = { sum: made.sum.add(t.sum), other: one }; made.other = x;", record);

// What is copied, or made, has more than properties in its cell.
for (const first of [
    "Object.assign({ }, start, { a: 1, b: 2, c: 3, d: 4, e: 5 })",
    "{ ...start, a: 1, b: 2, c: 3, d: 4, e: 5, f: 6, g: 7 }",
    "{ 0: one, ...start }",
    "{ ...start, get more() { return one; } }",
    "(delete start.other, start)",
    "Object.freeze(start)",
    "Object.preventExtensions(start)",
    "{ ...start, [Symbol.species]: one }",
])
    test("t = NEXT;", { first: [first], kind: ["copy"] });
test("const next = { }; next.sum = t.sum.add(x); next.a = next.b = next.c = next.d = next.e = next.f = i; t = next;", record);
test("t = { sum: t.sum.add(x), get other() { return one; } };", record);
test("t = { sum: t.sum.add(x), 0: one };", record);
test("const next = { }; next.sum = t.sum.add(x); next.a = next.b = next.c = next.d = next.e = next.f = i; t = next;", { ...record, place: "field", first: ["start"] });
test("t = new (make())(t.sum.add(x));", { ...record, ahead: "const make = () => class { constructor(sum) { this.sum = sum; } };" });

// A wrong guess is made once.
{
    const run = Function("list", "one", "let t = { sum: one, other: one }; for (let i = 0; i < list.length; i++) { const next = { sum: t.sum.add(list[i]) }; if (i & 1) next.other = one; t = next; } return t.sum;");
    noInline(run);
    for (let i = 0; i < testLoopCount * 4; ++i)
        run(amounts, one);
    if (numberOfDFGCompiles(run) > 6 && numberOfDFGCompiles(run) < 1000000)
        throw new Error(`${numberOfDFGCompiles(run)} compiles`);
}
