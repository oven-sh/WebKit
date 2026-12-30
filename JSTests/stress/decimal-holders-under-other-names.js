//@ slow!
//@ requireOptions("--useDecimal=1", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--useConcurrentJIT=0")
//@ runDefault("--validateGraphAtEachPhase=1")

load("./resources/decimal-holders.js", "caller relative");

// The fields are read through another object, so nothing has checked what goes round, and where it is handed on nothing can be checked.
test("const q = [t]; if (now) return t; t = new Money(q[0].other, q[0].sum.add(x)); if (i == 3) call(box.look, t);", { kind: ["money"], first: ["start"], loop: ["reduce"] });
// Two variables begin with one object.
test("if (now) { keep(seen, t); keep(seen, w); } t = NEXT; w = { sum: w.sum.add(x), other: w.other };", { kind: ["pair"], first: ["(w = NEW)"], ahead: "let w;", behind: "seen.push(w);" });
