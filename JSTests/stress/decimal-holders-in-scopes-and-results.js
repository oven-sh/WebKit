//@ slow!
//@ requireOptions("--useDecimal=1", "--thresholdForFTLOptimizeAfterWarmUp=1000")

load("./resources/decimal-holders.js", "caller relative");

const some = { kind: ["pair", "money", "nested"] };
const plain = { kind: ["record"], first: ["one"] };

// A function that is made behind the loop, or that is not always called, has the variable.
for (const [next, options] of [["NEXT", some], ["t.add(x)", plain]]) {
    test(`leave(); t = ${next};`, { ...options, behind: "call(() => keep(seen, t));" });
    test(`t = ${next}; leave();`, { ...options, behind: "if (mask & 4) call(() => { keep(seen, t); t = start; });" });
    test(`t = ${next}; if (now) call(look);`, { ...options, ahead: "const look = () => keep(seen, t);" });
    test(`if (now) call(() => keep(seen, t)); t = ${next};`, options);
    test(`if (now) last = look(); t = ${next};`, { ...options, ahead: "const look = () => t;" });
    test(`try { t = ${next}; if (now) call(undefined); } catch { keep(seen, t); }`, { ...options, behind: "call(() => keep(seen, t));" });
    test(`for (let j = 0; j < i; j++) t = ${next};`, { ...options, behind: "call(() => keep(seen, t));" });

    // It goes into what a closure makes and hands back.
    for (const made of ["[value, mask]", "({ value, mask })", "() => [value, mask]", "({ inner: { value }, mask })"]) {
        const ahead = `const wrap = value => ${made}, open = made => typeof made == "function" ? made() : made;`;
        test(`leave(); t = ${next};`, { ...options, ahead, behind: "last = wrap(t); keep(seen, last); last = open(last); seen.pop();" });
        test(`t = ${next}; if (now) keep(seen, open(wrap(t)));`, { ...options, ahead });
    }
    test(`t = ${next};`, { ...options, ahead: "const wrap = value => ({ value, mask }), again = value => [value, mask];", behind: "keep(seen, again(wrap(t)));" });
}
