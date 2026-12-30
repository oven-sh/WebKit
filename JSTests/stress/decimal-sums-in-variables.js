//@ requireOptions("--useDecimal=1", "--useFunctionDotArguments=1", "--thresholdForFTLOptimizeAfterWarmUp=1000")

// A sum in a variable of a scope is a new object in each turn, for all that can tell.

load("./resources/decimal-sums.js", "caller relative");

for (const place of ["captured", "lexical"]) {
    for (const body of ["T = T.add(x); leave();", "T = T.add(x); if (mask >> i & 1) seen.push(T);", "if (mask >> i & 1) keep(seen, T); T = T.add(x);",
        "const old = T; T = old.add(x); leave(); if (mask & 64) seen.push(old);", "const next = T.add(x); leave(); T = next;"])
        test(body.replaceAll("T", place));
}
