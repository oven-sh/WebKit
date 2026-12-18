//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--thresholdForOptimizeAfterWarmUp=200", "--thresholdForOptimizeAfterLongWarmUp=200", "--thresholdForOptimizeSoon=200", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=200")
//@ runDefault
// Only in this mode: in others the code may not have reached the FTL. One object in each turn takes 32 bytes. The heap counts in blocks, of up to 64 KB.

const turns = testLoopCount * 10;

function test(what, body) {
    if (!$vm.useDFGJIT() || !$vm.useFTLJIT())
        return;
    const run = Function("x", "one", "n", body);
    noInline(run);
    const [x, one] = [new Decimal("19.99"), new Decimal(1)];
    for (let i = 0; i < testLoopCount / 5; ++i)
        run(x, one, 50);
    const before = $vm.heapTotalBytesAllocated();
    run(x, one, turns);
    const bytes = $vm.heapTotalBytesAllocated() - before;
    if (bytes >= 8 * turns)
        throw new Error(`${what}: ${bytes} bytes in ${turns} turns`);
}

globalThis.keep = value => { globalThis.kept = value; };
noInline(keep);
globalThis.holder = { total: null, other: null };
let lexical;
for (const place of ["holder.total", "captured", "lexical", "record.total"]) {
    for (const body of ["T = T.add(one);", "if (i & 1) T = T.add(one);", "if (i & 1) T = T.add(one); else T = T.subtract(x);", "T = T.add(one); if (i === 7) keep(T);",
        "for (let j = 0; j < 1; ++j) T = T.add(one);"])
        test(`${place}: ${body}`, `let captured; const record = { total: x }; keep(() => captured); T = x; for (let i = 0; i < n; ++i) { ${body} } return record;`.replaceAll("T", place));
}

// The first variable of another scope has the same offset.
test("offsets", `const plus = (a, b) => a.add(b), list = [one]; keep(() => [plus, list]);
    return (function() { let total = x, other = x; keep(() => [total, other]); for (let i = 0; i < n; ++i) { total = plus(total, list[0]); other = other.add(list[0]); } return total; })();`);

// The loop is in the function that calls the closure.
const lists = [50, turns].map(length => Array.from({ length }, () => new Decimal(1)));
globalThis.listOf = length => lists[+(length > 50)];
globalThis.each = (list, f) => { for (let i = 0; i < list.length; ++i) f(list[i]); };
noInline(each);
test("each", "let total = x; each(listOf(n), y => { total = total.add(y); }); return total;");

test("reduce", "return listOf(n).reduce((record, y) => { record.total = record.total.add(y); return record; }, { total: x });");

globalThis.wrapper = { total: null, get value() { return this.total; }, set value(value) { this.total = value; } };
test("setter", "wrapper.value = x; for (let i = 0; i < n; ++i) wrapper.value = wrapper.value.add(one);");
test("shapes", "const rows = [{ total: one }, { first: 0, total: one }]; keep(rows); holder.total = x; for (let i = 0; i < n; ++i) holder.total = holder.total.add(rows[i & 1].total);");
test("branch", "let total = x, last = null; for (let i = 0; i < n; ++i) { total = total.add(one); if (i & 1) last = total; } return last;");

// The outer loop holds on to an older one.
test("outer", "holder.total = x; let less = 0; for (let k = 0; k < 2; ++k) { holder.total = holder.total.add(one); const before = holder.total; for (let i = 0; i < n; i += 2) holder.total = holder.total.add(one); less += before.lessThan(holder.total); } return less;");

for (const body of ["total = total ? total.add(one) : x;", "total = (total ?? x).add(one);", "if (total == null) total = x; else total = total.add(one);",
    "total = typeof total === 'object' ? total.add(one) : x;"])
    test(body, `let total; for (let i = 0; i < n; ++i) { ${body} } return total;`);

for (const body of ["holder.total = holder.total.add(one); holder.other = holder.other.add(x);", "holder.total = holder.total.add(one); second.total = second.total.add(x);",
    "holder.total = holder.total.add(one); second.first += i & 1; holder.other = holder.other.add(x);",
    "add(one);", "if (i & 1) add(one); else subtract(one);", "holder.total = x.add(one);",
    "list.forEach(add);", "list.forEach(subtract);"]) {
    test(body, `let total = holder.total = holder.other = x; const second = { first: 0, total: x }, add = y => { total = total.add(y); }, subtract = y => { total = total.subtract(y); };
        const list = [one]; keep(second); for (let i = 0; i < n; ++i) { ${body} } return total;`);
}
