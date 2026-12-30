//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=100")
//@ runDefault
// Only in this mode: in others the code may not have reached the FTL. An object in each turn takes at least 32 bytes. The heap counts in
// blocks, of up to 64 KB.

const one = new Decimal(1);
let shared;
function other() { }
noInline(other);
let texts = 0; // Functions of one text share their profiles.
function test(body, declaration = "", share = 0, collect = list => list) {
    const run = Function("one", "other", `${declaration}; return function (list) { ${body} }; // ${++texts}`)(one, other);
    noInline(run);
    const make = length => collect(Array.from({ length }, (_, i) => new Decimal(i).scale10(-2))), short = make(20);
    for (let i = 0; i < testLoopCount / 2; ++i)
        run(short);
    const turns = 20000, long = make(turns);
    const before = $vm.heapTotalBytesAllocated();
    run(long);
    const bytes = $vm.heapTotalBytesAllocated() - before;
    if ($vm.useFTLJIT() && bytes >= (8 + share * 160) * turns)
        throw new Error(`${body}: ${bytes} bytes in ${turns} turns`);
}

const money = `class Money { constructor(amount, unit) { this.amount = amount; this.unit = unit; } add(x) { return new Money(this.amount.add(x), this.unit); } }
    const zero = new Money(one, "EUR")`;
const hidden = `class Money { #amount; constructor(amount) { this.#amount = amount; } #next(x) { return this.#amount.add(x); } add(x) { return new Money(this.#next(x)); } }
    const zero = new Money(one)`;
const record = "const zero = { net: one, tax: one }";
const each = "function each(list, f) { for (let i = 0; i < list.length; ++i) f(list[i]); } noInline(each)";
for (const [place, declaration] of [["box.t", "const box = { t: null }"], ["box.inner.t", "let box = 0; box = { inner: { t: null } }"], ["outer", "let outer"], ["shared", ""]]) {
    for (const [values, next] of [[money, "t.add(x)"], [hidden, "t.add(x)"], [record, "{ net: t.net.add(x), tax: t.tax.add(x) }"], [record, "{ ...t, net: t.net.add(x) }"]]) {
        const turn = `t = ${next};`.replace(/\bt\b/g, place);
        test(`${place} = zero; for (const x of list) { ${turn} }`, `${values}; ${declaration}`);
        test(`${place} = zero; each(list, x => { ${turn} });`, `${values}; ${declaration}; ${each}`);
    }
}
test("box.t = zero; let i = 0; for (const x of list) { if (++i & 1) box.t = { net: box.t.net, tax: box.t.tax.add(x) }; else box.t = { net: box.t.net.add(x), tax: box.t.tax }; }", `${record}; const box = { t: null }`);
test("let t = zero; each(list, x => { t = t.add(x); }); return t;", `${money}; ${each}`);
// With a poll for traps the callback is too large to be inlined.
if (!jscOptions().usePollingTraps)
    test("let t = { left: zero, right: zero }; each(list, x => { t = { left: t.left.add(x), right: t.right.add(x) }; }); return t;", `${money}; ${each}`);
test("const t = { total: one }; each(list, x => { t.total = t.total.add(x); }); return t;", each);
test("box.t = zero; for (let i = 0; i < list.length; ++i) { if (!(i & 63)) other(); box.t = box.t.add(list[i]); }", `${money}; const box = { t: null }`, 1 / 64);
test("box.inner.t = zero; for (let i = 0; i < list.length; ++i) { box.inner.t = box.inner.t.add(list[i]); if (!(i & 63)) other(); }", `${money}; const box = { inner: { t: null } }`, 1 / 64);
test("let t = zero; each(list, x => { t = t.add(x); }); return t;", `${money.replace("return", "if (this.unit != 'EUR') throw 0; return")}; ${each}`);
test("box.t = zero; for (const x of list) box.t = { tax: box.t.tax, net: box.t.net.add(x) };", `${record}; const box = { t: null }`);
test("let t = zero; each(list, x => { if (numbers[0]) t = t.add(x); }); return t;", `let numbers = [0]; numbers = [1]; numbers = [2]; ${money}; ${each}`);
test("const box = ++calls & 1 ? { inner: { t: zero } } : { more: 1, inner: { t: zero } }; each(list, x => { box.inner.t = box.inner.t.add(x); });", `${money}; let calls = 0; ${each}`);
test("box.t = zero; for (const x of list) { if ('unit' in box.t) box.t = box.t.add(x); }", `${money}; const box = { t: null }`);
