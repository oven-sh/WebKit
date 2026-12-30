//@ slow!
//@ requireOptions("--useDecimal=1", "--thresholdForFTLOptimizeAfterWarmUp=1000")

// What comes to the head of the loop is not always what the loop makes.

load("./resources/decimal-holders.js", "caller relative");

for (const other of ["undefined", "null", "1", "ten", "Object.freeze(alias)", "Object.assign(alias, { more: 1 })", "new Proxy(alias, { })", "Object.create(alias)", "{ more: 1, ...alias }"]) {
    test("t = NEXT;", { first: [`mask & 4 ? ${other} : start`], kind: ["record", "copy", "money", "nested"] });
    test(`t = NEXT; if (now) t = ${other};`, { first: ["NEW"], kind: ["pair", "copy", "hidden"] });
}

// A copy has what can be enumerated, under the usual prototype.
for (const first of ["Object.defineProperty(start, 'other', { enumerable: false })", "Object.setPrototypeOf(start, { constructor: Array })", "Object.assign(start, { [Symbol.iterator]: 1, 0: 1 })"])
    test("t = NEXT;", { first: [first], kind: ["copy"] });
test("t = { ...t, sum: t.sum.add(x) };", { kind: ["money"] });
test("t = { ...t, ...alias, sum: t.sum.add(x) };", { kind: ["record"] });

test("try { if (now) throw t; t = NEXT; } catch (thrown) { count += thrown === t; }");
test("try { t = NEXT; if (now) call(undefined); } catch { keep(seen, t); }");
test("for (let j = 0; j < 2; j++) t = NEXT; if (now) keep(seen, t);");
test("let inner = t; for (let j = 0; j < i; j++) { const t = inner; inner = NEXT; } if (now) t = inner;");
