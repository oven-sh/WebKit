//@ requireOptions("--useDecimal=1", "--useFunctionDotArguments=1", "--thresholdForFTLOptimizeAfterWarmUp=1000")

// Something else gets at a sum that is in a property or in a variable.

load("./resources/decimal-sums.js", "caller relative");

// The other object may be the same.
test("a.total = a.total.add(x); if (mask >> i & 1) seen.push(b.total);");
test("const next = plus(a.total, x), old = b.total; a.total = next; sum += old.lessThan(limit);", "const limit = a.total.add(list[1]), plus = (p, q) => p.add(q);");
test("a.total = a.total.add(x); b.total = b.total.add(x);");
test("a.total = a.total.add(x); a.other = a.other.add(x);");
test("a.total = a.total.add(x); if (mask >> i & 1) a.other = a.total;");
test("a.total = a.other = a.total.add(x); if (mask >> i & 1) a.total = a.total.add(x);");
test("last = a.total; a.total = a.total.add(x);");
test("if (mask >> i & 1) last = a.total; a.total = a.total.add(x);");
test("a.total = a.total.add(x); if (mask >> i & 1) seen.push(shapes[i & 1].total);", "const shapes = [a, { first: 1, total: a.total }];");

// What it finds there is mostly something else, and it checks that later.
test("const got = (mask === 74 && i === 4 ? a : text).total; a.total = a.total.add(x); sum += got.length; last = got;", "const text = { total: 'text', other: null }; keep([], text);");
test("const got = (mask === 74 && i === 2 ? a : text).total; seen.push(got); sum += got.length; a.total = a.total.add(x);", "const text = { total: 'text', other: null }; keep([], text);");

test("captured = captured.add(x); const got = inner(); if (got !== null && mask >> i & 1) seen.push(got);", "const inner = () => mask & 32 ? captured : null;");
