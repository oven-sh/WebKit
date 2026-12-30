//@ requireOptions("--useDecimal=1", "--thresholdForFTLOptimizeAfterWarmUp=1000")

// Only an exit makes what holds the old sum, and that exit is in another block. The functions are small: no variable is alive for the exit alone.

const amounts = [new Decimal("0.25"), new Decimal("0.75")];
const same = value => value;
noInline(same);
let lexical;

function test(place, box, old, between = "") {
    const body = `const box = ${box.replace("old", place)}; ${place} = ${place}.add(amounts[i & 1]); ${between} if (i === stop) return same(box);`;
    const run = Function("holder", "amounts", "n", "stop", "same", `for (let i = 0; i < n; ++i) { ${body} }`);
    noInline(run);
    for (let i = 0; i < testLoopCount / 4; ++i)
        run({ total: lexical = new Decimal(0) }, amounts, 10, -1, same);
    const actual = old(run({ total: lexical = new Decimal(0) }, amounts, 10, 4, same)).toString();
    if (actual !== "2")
        throw new Error(`${body}: expected 2 but got ${actual}`);
}

test("holder.total", "{ field: old }", box => box.field);
test("holder.total", "{ field: old, n: 0 }", box => box.field, "if (i & 1) box.n = i;");
test("holder.total", "{ inner: { field: old } }", box => box.inner.field, "if (i & 1) same.odd = i;");
test("holder.total", "[old].values()", box => box.next().value);
test("lexical", "[old]", box => box[0]);
test("lexical", "(value => () => value)(old)", box => box(), "if (i & 1) same.odd = i;");
