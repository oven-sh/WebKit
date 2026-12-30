//@ requireOptions("--useDecimal=1", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--useConcurrentJIT=0")
//@ runDefault("--forceGCSlowPaths=1")
//@ runDefault("--useZombieMode=1")

load("./resources/decimal-holders.js", "caller relative");

// What is stored is the object that the loop began with, or has to be made.
for (const turn of ["if (now) box.spare.t = t; t = NEXT;", "t = NEXT; if (now) box.spare.t = t;", "if (now) t = NEXT; else box.spare.t = t;"])
    test(turn, { kind: ["pair", "money", "nested"], ahead: "start.SUM;" });
