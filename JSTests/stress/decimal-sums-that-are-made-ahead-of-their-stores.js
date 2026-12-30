//@ requireOptions("--useDecimal=1", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--useObjectAllocationSinking=0")

load("./resources/decimal-holders.js", "caller relative");

for (const place of ["field", "path", "outer", "global"])
    test("box.first = null; const sum = x.add(one); last = t; t = sum;", { first: ["one"], place, kind: ["record"] });
