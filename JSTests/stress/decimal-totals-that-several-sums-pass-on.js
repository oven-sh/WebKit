//@ requireOptions("--useDecimal=1")
//@ defaultRun
//@ runDefault("--useConcurrentJIT=0", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000")
// They change their sign and their exponent, get to 0, and grow out of 64 bits.

const lists = [["0.25", "-1", "-3.125", "40", "0.875", "0.875"], ["-0", "0", "-0", "-0"], ["1", "1", "-1", "-1"], ["9223372036854775807", "-9223372036854775807", "1e-30", "5"], ["1e6144", "-9e6144", "9e6144", "1"], ["NaN", "1"], ["1", "Infinity", "-Infinity", "2"], ["100", "0.001", "-99.999", "1e20"]]
    .map(texts => texts.map(text => new Decimal(text)));
for (const turn of ["total = total.add(x).add(y)", "total = total.add(x); total = total.subtract(y)", "total = y.add(x.add(total))", "total = x.subtract(total).add(y)", "total = total.add(total).subtract(y)", "total = total.add(x); if (i & 2) total = total.subtract(y)",
    "const next = total.add(other).subtract(x); total = other; other = next", "holder.total = holder.total.add(x).subtract(y)"]) {
    const make = comment => Function("list", "start", `let total = start, other = start; const holder = { total }; escape(holder); for (let i = 0; i < list.length; i += 2) { const x = list[i], y = list[i + 1]; ${turn}; } return [total, other, holder.total]; function escape() { } // ${comment}`);
    const run = make("optimized"), model = make("not optimized"), show = values => String(values.map(value => `${value.toExponential()} ${value.exponent()}`));
    noInline(run);
    noDFG(model);
    const expected = lists.map(list => show(model(list, list[1])));
    for (let i = 0; i < testLoopCount / 3; ++i) {
        const list = lists[i % lists.length], result = show(run(list, list[1]));
        if (result !== expected[i % lists.length])
            throw new Error(`${turn}; ${list.map(String)}: ${result}`);
    }
}
