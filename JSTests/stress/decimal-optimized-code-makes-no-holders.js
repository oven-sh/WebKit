//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=100")
//@ runDefault
//@ runDefault("--useDecimalReuse=0")
// Only in these modes: in others the code may not have reached the FTL. An object in each turn takes at least 32 bytes. The heap counts in
// blocks, of up to 64 KB.

const one = new Decimal(1);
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
for (const declaration of [money, hidden]) {
    for (const first of ["zero", "new Money(one, 'EUR')"]) {
        test(`let t = ${first}; for (const x of list) t = t.add(x); return t;`, declaration);
        test(`return list.reduce((t, x) => t.add(x), ${first});`, declaration);
        test(`let t = ${first}; for (const x of list) { if (!x.equals(one)) t = t.add(x); } return t;`, declaration);
    }
}

const record = "const zero = { net: one, tax: one }";
for (const next of ["{ net: t.net.add(x), tax: t.tax.add(x) }", "{ net: t.tax, tax: t.net.add(x) }", "{ ...t, net: t.net.add(x) }"]) {
    for (const first of ["zero", "{ net: one, tax: one }", "{ ...zero }"])
        test(`return list.reduce((t, x) => (${next}), ${first});`, record);
}
for (const first of ["{ net: one, tax: one }", "{ ...zero }"])
    test(`return list.reduce((t, x) => { t.net = t.net.add(x); other(); return t; }, ${first});`, record);
test("let t = { total: one, count: 0 }; for (const x of list) t = { total: t.total.add(x), count: t.count + 1 }; return t;");
test("let t = { left: zero, right: zero }; for (const x of list) t = { left: t.left.add(x), right: t.right.add(x) }; return t;", money);
test("let t; for (let i = 0; i < 2; ++i) { t = zero; for (const x of list) t = t.add(x); } return t;", money);

// No other code has the object that a turn has made.
test("let t = new Money(one, 'EUR'); for (const x of list) { other(); t = t.add(x); } return t;", money);
test("return list.reduce((t, x) => { other(); return t.add(x); }, new Money(one, 'EUR'));", money);

// One turn in 16 lets it be seen.
for (const turn of ["if (!(++i & 15)) seen = t; t = t.add(x);", "t = t.add(x); if (!(++i & 15)) seen = t;", "if (!(++i & 15)) other(); t = t.add(x);"])
    test(`let t = zero, i = 0; for (const x of list) { ${turn} } return t;`, `${money}; let seen`, 1 / 16);

// A variable of a closure has an object, which is used again.
for (const collect of jscOptions().useDecimalReuse ? [list => new Set(list), list => new Map(list.entries())] : [])
    test("let total = one; list.forEach(x => { total = total.add(x); }); return total;", "", 0, collect);

// What another caller has passed to reduce() does not count against this one.
for (const [add, first, others] of [["(t, x) => t.add(x)", one, { add() { return this; } }], ["(t, x) => ({ sum: t.sum.add(x) })", { sum: one }, { more: 1, sum: one }]]) {
    const callback = Function(`return ${add}`)(), list = Array(20).fill(one);
    Array(testLoopCount * 20).fill(one).reduce(callback, first);
    for (let i = 0; i < 400; ++i)
        list.reduce(callback, others);
    globalThis.first = { value: first };
    test(`return list.reduce(${add}, first.value);`);
}

// A function has the variable, or makes something of the total.
for (const declaration of [money, "const zero = one"]) {
    test("let t = zero; for (const x of list) { t = t.add(x); } return () => t;", declaration);
    test("let t = zero; const get = () => t; for (const x of list) { t = t.add(x); } return get();", declaration);
    for (const made of ["[value, list]", "({ value, list })", "() => [value, list]"])
        test(`let t = zero; const wrap = value => ${made}; for (const x of list) { t = t.add(x); } return wrap(t);`, declaration);
}
