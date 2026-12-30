//@ slow!
//@ requireOptions("--useDecimal=1", "--thresholdForFTLOptimizeAfterWarmUp=1000")

load("./resources/decimal-holders.js", "caller relative");

// One place in a turn makes an object that holds the last one, and hands it on. Another place may not write into it then.
for (const place of ["outer", "global", "variable", "local"]) {
    const first = ["start"];
    for (const handOn of ["seen.push(t);", "if (i & 1) seen.push(t);", "keep(seen, t);", "last = t;", ""])
        test(`if (now) { t = { sum: t.sum.add(x), other: t }; ${handOn} } else t = NEXT;`, { first, place, kind: ["record"], collects: true });
    test("if (now) { t = new Money(t.sum.add(x), t); seen.push(t); } else t = NEXT;", { first, place, kind: ["money"] });
    for (const held of ["t", "t.inner"]) {
        for (const kept of ["t", "t.inner"]) {
            const next = back => `{ inner: { sum: t.inner.sum.add(x), back: ${back} }, other: one }`;
            test(`if (now) { t = ${next(held)}; seen.push(${kept}); } else t = ${next(null)};`, { first, place, kind: ["nested"], ahead: "start.inner.back = null;" });
        }
    }
}

// The same in a field of an argument that no closure has.
const turn = place => `
    if (i & 1)
        ${place} = { sum: ${place}.sum.add(list[i]), last: ${place}.last };
    else {
        ${place} = { sum: ${place}.sum.add(list[i]), last: ${place} };
        kept.push(${place});
    }`;
for (const loop of [
    `for (let i = 0; i < list.length; ++i) { ${turn("box.total")} }`,
    `for (let i = 0; i < list.length; ++i) { const inner = box.inner; ${turn("inner.total")} }`,
    `for (let i = 0; i < list.length; ++i) { const inner = box.inner; ${turn("inner.total")} if (list.length & 64) box.inner = box; }`,
    `for (let k = 0; k < 1; ++k) { for (let i = 0; i < list.length; ++i) { ${turn("box.total")} } }`,
    `let i = -1; for (const amount of list) { ++i; ${turn("box.total")} }`,
]) {
    const add = Function("box", "list", "kept", loop);
    noInline(add);
    for (let i = 0; i < testLoopCount; ++i) {
        const kept = [], total = { sum: ten, last: null };
        add({ total, inner: { total } }, amounts, kept);
        const sums = kept.map(total => total.sum).join();
        if (sums !== "10.25,12.5,15.5")
            throw new Error(`${loop}: got ${sums}`);
    }
}
