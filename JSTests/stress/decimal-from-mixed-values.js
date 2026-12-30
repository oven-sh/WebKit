//@ requireOptions("--useDecimal=1")
//@ defaultRun
//@ runDefault("--useConcurrentJIT=0", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000")
// new Decimal() of integers among other values.

const values = [0, -0, 1, -1, 10, -10, 1200, 2 ** 31 - 1, -(2 ** 31), 2 ** 31, 1000000000, 0.5, "1200", "-0", 7n], one = new Decimal(1);
for (const use of ["new Decimal(value)", "new Decimal(value).add(one)", "new Decimal(value).exponent()", "new Decimal(value).toString()", "new Decimal(value).equals(new Decimal(String(value)))"]) {
    const convert = Function("value", "one", `return ${use}`), show = result => result instanceof Decimal ? `${result.toExponential()} ${result.exponent()}` : String(result);
    noInline(convert);
    const expected = values.map(value => show(convert(String(value), one)));
    for (let i = 0; i < testLoopCount; ++i) {
        const result = show(convert(values[i % values.length], one));
        if (result !== expected[i % values.length])
            throw new Error(`${use} of ${values[i % values.length]}: ${result}`);
    }
}
