//@ requireOptions("--useDecimal=1", "--thresholdForFTLOptimizeAfterWarmUp=1000")

// Each object is held twice, so there are 2^40 ways to the first.
function keep(value) { }
noInline(keep);
const f = Function("keep", "list", "now", `
    let total = list[0];
    for (let i = 0; i < list.length; i++) {
        total = total.add(list[i]);
        let a = { x: i, y: i };
        ${"a = { x: a, y: a };".repeat(40)}
        if (now)
            keep(a);
    }
    return total;`);
noInline(f);

const list = [new Decimal("0.5"), new Decimal("1.25")];
for (let i = 0; i < testLoopCount; i++) {
    if (f(keep, list, i & 1).toString() !== "2.25")
        throw new Error("bad total");
}
