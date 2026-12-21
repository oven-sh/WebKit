//@ slow!
//@ requireOptions("--useDecimal=1", "--thresholdForFTLOptimizeAfterWarmUp=1000")

// The object that the first turn begins with has other names.

load("./resources/decimal-holders.js", "caller relative");

const given = { first: ["start"], loop: ["index", "reduce"] };
test("if (now) alias.SUM = x; t = NEXT;", given);
test("if (now) start.other = x; t = NEXT;", given);
test("if (now) call(object => { object.SUM = one; }, start); t = NEXT;", given);
test("if (now) call(object => { delete object.other; }, start); t = NEXT;", given);
test("if (now) call(object => { object.more = 1; }, start); t = NEXT;", given);
test("if (now) call(Object.freeze, start); t = NEXT;", given);
test("if (now) call(object => { Object.defineProperty(object, 'other', { get: () => ten, configurable: true, enumerable: true }); }, start); t = NEXT;", given);
test("if (now) t.SUM = x; t = NEXT;");
test("if (now) t.more = x; t = NEXT;");
test("if (now) continue; alias.SUM = x; t = NEXT;", { first: ["start"] });
test("const sum = t.SUM; if (now) alias.SUM = x; count += sum === t.SUM; t = NEXT;", { first: ["start"] });

// It is reached through an object that is not made either.
for (const [holder, read] of [["{ held: t }", "holder.held"], ["[t]", "holder[0]"], ["() => held", "holder()"]])
    test(`const held = t, holder = ${holder}; if (now) call(object => { object.SUM = one; }, alias); t = ${read}; t = NEXT;`, { first: ["start"] });

// What a fold begins with is still in a variable.
test("leave(); t = NEXT;", { first: ["first"], loop: ["reduce"], ahead: "const first = NEW;", behind: "if (mask & 4) keep(seen, first);" });
test("if (now) first.SUM = x; t = NEXT;", { first: ["first"], loop: ["index", "reduce"], ahead: "const first = NEW;" });
