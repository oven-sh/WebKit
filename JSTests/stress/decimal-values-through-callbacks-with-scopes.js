//@ requireOptions("--useDecimal=1", "--useConcurrentJIT=0", "--thresholdForOptimizeAfterWarmUp=100", "--thresholdForFTLOptimizeAfterWarmUp=1000")
//@ runDefault
//@ runDefault("--usePolyvariantDevirtualization=0")
// Only in these modes: it is many compilations.
// The scopes of a function are not read before it is known to be the one that is called.

const one = new Decimal(1), make = a => b => c => (x, y) => x.add(y).add(a).add(b).add(c), others = Array.from({ length: 12 }, (_, i) => Function(`return ${i}`));
for (const turn of ["x = f(x, list[i]);", "if (list[i] !== list) x = f(x, list[i]);"]) {
    for (const given of ["list.given", "list.given ?? ((x, y) => x.add(y).add(a).add(b).add(c))"]) {
        const fold = Function("list", "f", "x", `for (let i = 0; i < list.length; ++i) { ${turn} } return x; // ${given}`);
        for (let i = 0; i < testLoopCount / 10; ++i)
            fold([one, one], others[i % others.length], one);
        const outer = Function("fold", `return a => b => c => (list, x) => fold(list, ${given}, x); // ${turn}`)(fold), run = outer(one)(one)(one), list = Object.assign([one, one], { given: null });
        outer(one)(one)(one);
        noInline(run);
        const warmUp = calls => {
            for (let i = 0; i < calls; ++i) {
                list.given = given === "list.given" ? make(one)(one)(one) : null;
                if (String(run(list, one)) !== "9")
                    throw new Error(`${turn} ${given}: ${String(run(list, one))}`);
            }
        };
        warmUp(testLoopCount / 3);
        for (const [other, expected] of [[{ a: 1.5, b: 1.5 }, "TypeError"], ["text", "TypeError"], [Object, "1"], [Object.is, "true"], [others[2].bind(), "2"], [others[3], "3"], [new Proxy(others[4], { }), "4"]]) {
            for (const length of [0, 1]) {
                let result;
                try {
                    result = String(run(Object.assign([one, one].slice(0, length), { given: other }), one));
                } catch (error) {
                    result = error.name;
                }
                if (result !== (length ? expected : "1"))
                    throw new Error(`${turn} ${given}: ${result}, expected ${expected}`);
            }
            warmUp(10);
        }
    }
}
