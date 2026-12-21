//@ requireOptions("--useDecimal=1", "--useFunctionDotArguments=1", "--thresholdForFTLOptimizeAfterWarmUp=1000")

// Other ways to an object of an earlier turn.

load("./resources/decimal-sums.js", "caller relative");

// A function finds it among the arguments of its caller.
function argumentOfCaller(list) { list.push(argumentOfCaller.caller.arguments[7]); }
noInline(argumentOfCaller);
test("own = (own ?? x).add(x); argumentOfCaller(seen);");

// Two nodes take turns in one object, unless they are of two realms.
test("if (mask >> i & 1) a.total = a.total.add(x); else a.total = a.total.subtract(x); leave();");
test("a.total = a.total.add(x); leave(); a.total = a.total.add(x);");
globalThis.foreign = createGlobalObject().eval("(function(n) { return new Decimal(n); })");
test("a.total = foreign(i); a.total = x.add(x);");

// The sum is in registers, and an object in a branch only.
test("total = total.add(x); if (mask >> i & 1) last = total;", "let total = a.total;");
test("total = total.add(x); if (mask >> i & 1) { local = last; last = total; }", "let total = a.total;");
test("total = total.add(x); if (mask >> i & 1) captured = total; else seen.push(captured);", "let total = a.total;");

// The inner loop starts anew.
test("const before = a.total; for (let j = 0; j < 2; j++) a.total = a.total.add(x); seen.push(before);");
test("const row = rows[i & 1]; for (let j = 0; j < 2; j++) row.total = row.total.add(x);");

// Only an exit makes the object that holds the old one.
test("const callee = callees[mask === 74 && i === 4 ? 1 : 0], box = { old: a.total }; a.total = a.total.add(x); sum += callee(box);", "const callees = [box => 1, box => seen.push(box.old)];");
test("const callee = callees[mask === 74 && i === 4 ? 1 : 0], box = { a: { b: { c: { d: a.total } } } }; a.total = a.total.add(x); sum += callee(box);", "const callees = [box => 1, box => seen.push(box.a.b.c.d)];");

// This is last: a comparison calls it.
let compared = [];
Decimal.prototype.valueOf = function() { compared.push(this); return 0; };
test("local = (local ?? x).add(x); if (i === 0) compared.length = 0; sum += local == i; if (i === 4) seen.push(...compared);");
