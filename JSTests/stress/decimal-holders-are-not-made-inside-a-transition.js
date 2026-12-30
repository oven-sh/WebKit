//@ runDefault("--useDecimal=1", "--useConcurrentJIT=0", "--useConcurrentGC=0", "--slowPathAllocsBetweenGCs=31", "--useZombieMode=1", "--thresholdForFTLOptimizeAfterWarmUp=1000")

// The record is made ahead of what may change it. That must not be between the store of a new property and the store of the structure.
const one = new Decimal(1), amounts = Array(40).fill(one);

function test(create, names) {
    const first = Function("one", `return { ${names.map(name => `${name}: one`)} };`);
    const run = Function("list", "start", "others", "pool", `
        let t = start;
        for (let i = 0; i < list.length; ++i) {
            if (i & 1) {
                const entry = pool[i], value = entry.value;
                entry.value = null;
                others[i].more = value;
            }
            const x = list[i];
            t = { ${names.map(name => `${name}: t.${name}.add(x)`)} };
        }
        return t.a; // ${create}`);
    noInline(run);
    for (let round = 0; round < testLoopCount / 15; ++round) {
        const others = amounts.map(create), pool = amounts.map((amount, turn) => ({ value: { turn } }));
        // Else the collections fall into step with the rounds, and may always miss that place.
        for (let size = round % 11; size--;)
            globalThis.noise = Array(size * 9);
        run(amounts, first(one), others, pool);
        for (let i = 1; i < others.length; i += 2) {
            if (others[i].more.turn !== i)
                throw new Error(`lost the value of turn ${i}`);
        }
    }
}

// The second has room for one more in its cell.
for (const create of [() => ({ p: 0, q: 0 }), () => ({ p: 0, q: 0, r: 0 })]) {
    for (const names of ["ab", "abc", "abcd"])
        test(create, [...names]);
}
