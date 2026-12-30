//@ requireOptions("--useDecimal=1", "--useFunctionDotArguments=1", "--thresholdForFTLOptimizeAfterWarmUp=1000")

// The object of the last turn is not always free.

load("./resources/decimal-sums.js", "caller relative");

// It is another place in each turn.
test("rows[i & 1].total = rows[i & 1].total.add(x);");
test("const row = rows[mask >> i & 1]; row.total = a.total.add(x);");
test("b.total = b.total.add(x); if (mask >> i & 1) { seen.push(b); b = { total: b.total, other: x }; }", "seen.push(b); b = { total: b.total, other: b.total, toString() { return String(this.total); } };");
test("let own = a.total; own = own.add(x); closures.push(() => own); if (i === 4) seen.push(...closures.map(f => f()));", "const closures = [];");

// What reads it is neither a load nor a call.
test("parameter = parameter.add(x); if (mask >> i & 1) seen.push(arguments[6]);");
test("sum += step(a, a.total, x, numbers[i]); /* leave() */", "function step(a, old, x, number) { a.total = old.add(x); return number + 1; }");

// Of several nodes, one has to leave the old object alone.
test("const old = a.total; a.total = old.add(x); a.other = old; a.total = a.total.add(x); a.total = a.total.add(x);");
test("if (mask >> i & 1) { seen.push(a.total); a.total = a.total.add(x); seen.push(a.total); } a.total = a.total.add(x);");
test("a.total = a.total.add(x); if (mask >> i & 2) break; last = a.total = a.total.add(x);");

// It may be an object that was there before.
test("a.total = a.total.add(x); a.total = mask >> i & 1 ? a.total.negate() : x; sum += a.total.lessThan(x);");
