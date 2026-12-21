//@ requireOptions("--useDecimal=1", "--useFunctionDotArguments=1", "--thresholdForFTLOptimizeAfterWarmUp=1000")

// What has the property comes from the last turn.

load("./resources/decimal-sums.js", "caller relative");

const ahead = "let holder = a, spare = b; const same = value => value;";
test("holder.total = holder.total.add(x); holder = same(holder); leave();", ahead);
test("if (mask >> i & 1) continue; holder.total = holder.total.add(x); holder = same(holder);", ahead);
test("holder.total = holder.total.add(x); [holder, spare] = [spare, holder];", ahead);
test("holder.total = holder.total.add(x); if (mask >> i & 1) holder = b;", ahead);
test("holder.total = holder.total.add(x); holder = mask >> i & 1 ? spare : holder; spare = same(spare);", ahead);
test("for (let j = 0; j < 2; j++) { holder.total = holder.total.add(x); holder = same(holder); } [holder, spare] = [spare, holder];", ahead);

// A setter can be left for the interpreter before it has stored anything.
test("wrapper.value = wrapper.value.add(x); leave();", "const wrapper = { get value() { return a.total; }, set value(value) { a.total = value; } }; keep([], wrapper);");
test("set(a, a.total.add(x), numbers[i]); /* leave() */", "function set(a, value, number) { const next = number + 1; a.total = value; return next; }");
