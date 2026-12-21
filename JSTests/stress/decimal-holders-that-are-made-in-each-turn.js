//@ requireOptions("--useDecimal=1", "--thresholdForFTLOptimizeAfterWarmUp=1000", "--useConcurrentJIT=0")
//@ runDefault("--forceGCSlowPaths=1")
//@ runDefault("--useZombieMode=1")

const one = new Decimal(1), list = [1, 2, 3, 4, 5].map(x => new Decimal(x));
function keep(seen, value) { seen.push(value); }
noInline(keep);
const show = value => value instanceof Decimal || Object(value) !== value ? String(value) : `{${Object.values(value).map(show)}}`;

// An object that an inlined closure makes stays in its frame. The second is only found to stay once the first does, and it takes t along.
for (const turn of ["if (i == 2) keep(seen, a); else if (now) { const b = wrap(t); if (i & 1) a.held = b; }", "if (now) { const b = wrap(t); if (i == 4) keep(seen, a); else a.held = b; }"]) {
    const [plain, optimized] = ["plain", "optimized"].map(copy => Function("keep", "one", `return function(list, mask, wrap, make) { // ${copy}
        let seen = [], t = { sum: one, other: one };
        for (let i = 0; i < list.length; ++i) {
            const x = list[i], now = mask >> i & 1, a = make();
            ${turn}
            t = { sum: t.sum.add(x), other: t.other.add(t.sum) };
        }
        return [t, seen];
    }`)(keep, one));
    noDFG(plain);
    noInline(optimized);
    for (let i = 0; i < testLoopCount / 2; ++i) {
        const run = f => f(list, i & 31, held => ({ held, i }), () => ({ held: null, i })), actual = run(optimized);
        if (i % 97 < 2 && show(actual) !== show(run(plain)))
            throw new Error(`${turn}, ${i}: expected ${show(run(plain))} but got ${show(actual)}`);
    }
}
