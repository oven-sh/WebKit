//@ slow!
//@ requireOptions("--useDecimal=1", "--thresholdForFTLOptimizeAfterWarmUp=1000")

// The object that a turn makes is stored where the last one was.

load("./resources/decimal-holders.js", "caller relative");

const first = ["start"], loop = ["index", "each"], kind = ["pair", "money", "nested"];
for (const place of ["variable", "field", "path", "outer", "global"]) {
    test("t = NEXT;", { first, loop, place });
    test("if (now) keep(seen, t); t = NEXT;", { first, loop, place, kind });
    test("if (now) call(box => seen.push(box.look()), box); t = NEXT;", { first, loop, place, kind });
    test("const next = NEXT; leave(); t = next;", { first, loop, place, kind });
}

for (const turn of [
    "t = NEXT; if (now) keep(seen, t);",
    "t = NEXT; if (now) last = t;",
    "t = NEXT; if (now) last = t.SUM;",
    "t = NEXT; if (now) seen.push(t.SUM);",
    "t = NEXT; if (now) box.spare.t = t;",
    "t = NEXT; if (now) alias.other = t.SUM;",
    "if (now) call(box => seen.push(box.look().SUM), box); t = NEXT;",
    "const old = t; t = NEXT; if (now) keep(seen, old);",
    "const old = t; t = NEXT; if (now) keep(seen, old.SUM);",
    "const old = t; t = NEXT; count += old === t;",
    "const old = t.SUM; t = NEXT; if (now) keep(seen, old);",
    "const old = t; t = NEXT; leave(); if (mask > 99) keep(seen, old);",
    "const old = t.SUM; t = NEXT; leave(); if (mask > 99) keep(seen, old);",
    "const old = { held: t }; t = NEXT; leave(); if (mask > 99) keep(seen, old);",
    "const next = NEXT; if (now) keep(seen, t); t = next;",
    "const next = NEXT; last = t; t = next;",
    "const next = NEXT; last = t.SUM; t = next;",
    "const next = NEXT; if (now) throw new RangeError; t = next;",
    "const next = NEXT; if (!now) t = next;",
    "const next = NEXT; t = next; last = t; t = NEXT;",
    "const next = NEXT; box.spare.t = next; t = next;",
    "const next = NEXT; t = next; box.spare.t = next; box.spare = now ? { t: start } : box.spare;",
    "leave(); t = NEXT;",
    "t = NEXT; leave();",
    "t = NEXT; if (now) t = start;",
    "t = NEXT; if (now) t.more = x;",
    "t = NEXT; if (now) t.SUM = x;",
    "t = NEXT; if (now) t.other = t.SUM;",
    "t = NEXT; if (now) delete t.other;",
    "t = NEXT; if (now) Object.freeze(t);",
    "try { if (now) throw t; t = NEXT; } catch (thrown) { keep(seen, thrown); }",
    "for (let k = 0; k < 2; k++) t = NEXT; if (now) keep(seen, t);",
])
    test(turn, { first, place: "field", kind });
