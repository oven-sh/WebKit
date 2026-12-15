//@ slow!
//@ requireOptions("--useDecimal=1", "--thresholdForFTLOptimizeAfterWarmUp=1000")

// An object that holds a Decimal and that the next turn replaces.

load("./resources/decimal-holders.js", "caller relative");

const both = { loop: ["index", "reduce"] };
test("t = NEXT; leave();", both);
test("leave(); t = NEXT;", both);
test("if (now) t = NEXT;", both);
test("if (now) keep(seen, t); t = NEXT;", both);
test("t = NEXT; if (now) keep(seen, t);");
test("if (now) keep(seen, t.SUM); t = NEXT;");
test("if (now) last = t; t = NEXT;");
test("if (now) count += t === start; t = NEXT;");
test("if (now) count += t === last; last = t; if (i & 1) t = NEXT;");
test("if (now) break; t = NEXT;");
test("t = NEXT; if (now) t = start;");
test("t = NEXT; if (now) t = NEW;");
test("[t, last] = [last, NEXT];", { ahead: "last = alias;" });
