//@ requireOptions("--useDecimal=1", "--useFunctionDotArguments=1", "--thresholdForFTLOptimizeAfterWarmUp=1000")

// A sum that stays an object, since it begins as undefined.

load("./resources/decimal-sums.js", "caller relative");

test("local = local ? local.add(x) : x; leave();");
test("local = local ? local.add(x) : x; if (mask >> i & 1) seen.push(local);");
test("last = local; local = local ? local.add(x) : x;");
test("if (mask >> i & 1) last = local; local = (local ?? x).add(x);");
test("const old = local; local = (old ?? x).add(x); leave(); if (mask & 64) seen.push(old);");
test("const next = (local ?? x).add(x); if (mask >> i & 1) continue; last = local; local = next;");
test("const up = (local ?? x).add(x), down = (local ?? x).subtract(x); local = mask >> i & 1 ? up : down; last = mask >> i & 1 ? down : up;");
test("[local, last] = [last, (local ?? x).add(x)];");
test("local = (local ?? x).add(x); for (let j = 0; j < 2; j++) { if (mask >> i & 1) seen.push(local); local = local.add(x); }");
test("try { local = (local ?? x).add(x); if (mask >> i & 1) throw local; } catch (error) { seen.push(error); }");
test("local = (local ?? x).add(x); a.total = a.total.add(x);");
