//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--thresholdForOptimizeAfterWarmUp=200", "--thresholdForOptimizeAfterLongWarmUp=200", "--thresholdForOptimizeSoon=200", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--thresholdForFTLOptimizeSoon=1000")
//@ runDefault
// Only in this mode: in others the code may not have reached the FTL.
// A variable starts as a Decimal or as something else, which has met a test on its way. The program tells them apart by other means.

if (!$vm.useFTLJIT())
    quit();

const x = new Decimal(1), list = new Array(20).fill(x), none = [], isSet = value => !!value;
noInline(isSet);
function exitsOf(start, values, loop = "for (let i = 0; i < list.length; ++i) { if (has) total = total.add(list[i]); }") {
    const counts = { entered: 0, ended: 0 };
    const f = Function("value", "has", "list", "none", "counts", "isSet", "x", `let total = ${start}; const isOptimized = $vm.ftlTrue(); ${loop} counts.entered += isOptimized; counts.ended += isOptimized & $vm.ftlTrue(); return total;`);
    const isDecimal = values.map(value => f(value, false, none, none, counts, isSet, x) instanceof Decimal);
    noInline(f);
    for (let i = 0; i < testLoopCount * 2; ++i) {
        f(values[i % values.length], isDecimal[i % values.length], list, none, counts, isSet, x);
        if (i < values.length)
            edenGC(); // The profile of an argument has the last of them, until a collection takes note.
    }
    if (!counts.ended)
        throw new Error(`${start}: not optimized`);
    return counts.entered - counts.ended;
}

for (const [start, ...values] of [["value && x", x, null], ["value && x", x, 0], ["value === null ? value : x", x, null], ["null === value ? value : x", x, null], ["value == null ? value : x", x, null],
    ["value instanceof Decimal ? x : value", x, null], ["has ? x : value", x, null], ["Boolean(value) ? x : value", x, null], ["isSet(value) ? x : value", x, null], ["value === x ? x : value", x, null],
    ["typeof value === 'object' ? x : value", x, undefined], ["typeof value === 'number' ? value : x", x, 1], ["typeof value === 'string' ? value : x", x, "a"], ["isSet(0) === undefined ? x : value", x, null],
    ["value ?? x", null, "a"], ["value ?? x", x, null, 1], ["value || x", null, "a"], ["value ?? new Decimal(1)", null, "a"], ["typeof value === 'object' ? value : x", x, 1, { }], ["typeof value === 'number' ? x : value", x, 1, "a"],
    ["typeof value === 'string' ? x : value", x, 1, "a"]]) {
    if (exitsOf(start, values))
        throw new Error(`${start}; ${values.map(String)}`);
}

// The check stays behind the test.
for (const rate of ["value", "value ? new Decimal(2) : undefined"]) {
    if (exitsOf("x", [x, undefined], `const rate = ${rate}; for (let i = 0; i < list.length; ++i) total = total.add(rate ?? (i & 1 ? list[i] : new Decimal(1)));`))
        throw new Error(`${rate}: moved out of the loop`);
}

// It tells them apart by another test.
if (exitsOf("typeof value === 'object' ? value : x", [x, null, 0], "for (let i = 0; i < list.length; ++i) { if (total) total = total.add(list[i]); }"))
    throw new Error("tested again");

// What is called beside functions that are inlined has a profile of its own, unless the call is in a function that is inlined too.
const holder = { nothing: null };
for (const [value, nothing] of [["f()", `${"isSet(0);".repeat(30)} return null;`], ["helpers.call(f)", "return holder.nothing;"], ["helpers.choose(kind, holder)", ""]]) {
    const helpers = { call: f => f(), choose(kind, holder) { let value; switch (kind) { case 0: case 1: value = x.add(x); break; case 2: value = x.negate(); break; case 3: value = x.abs(); break; default: value = holder.nothing; } return value; } };
    const makers = [() => () => x.add(x), () => () => x.negate(), Function("holder", "isSet", `return () => { ${nothing} }`)], counts = { exits: 0 };
    const run = Function("helpers", "counts", `return (f, kind, holder) => { const isOptimized = $vm.ftlTrue(), value = ${value}, result = kind < 4 ? value.add(value) : value; counts.exits += isOptimized & !$vm.ftlTrue(); return result; }`)(helpers, counts);
    noInline(run);
    for (let i = 0; i < testLoopCount; ++i) {
        holder.nothing = i & 1 ? null : undefined;
        run(makers[i % 5 >> 1](holder, isSet), i % 5, holder);
    }
    if (counts.exits)
        throw new Error(`${value}: ${counts.exits} exits`);
}

// The test lets null pass. That is learned once.
for (const [start, loop] of [["typeof value === 'object' ? value : x"], ["typeof value === 'object' ? value : new Decimal(1)", "for (const y of has ? list : none) total = total.add(y);"], ["value === undefined ? new Decimal(1) : value"]]) {
    const exits = exitsOf(start, [x, null, undefined], loop);
    if (exits > jscOptions().osrExitCountForReoptimization + 1)
        throw new Error(`${start}: ${exits} exits`);
}
