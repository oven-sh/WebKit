const misses = $vm.missesOfInlineCaches, hasJIT = $vm.useJIT(), tier = globalThis.requiredTier ?? 1;
const inherit = (prototype, depth = 1) => depth ? inherit(Object.create(prototype), depth - 1) : prototype;
const define = (object, key, descriptor) => Object.defineProperty(object, key, { configurable: true, ...descriptor });
const fill = (object, count) => {
    for (let i = 0; i < count; ++i)
        object["filler" + i] = i;
    return object;
};
const symbol = Symbol();
let serial = 0;

// `base` gives the o of the expression for each call. It is `before` until `change` has run, and `after` from then on.
function check(expression, { base, key, before, change, after, crowd, isCached = true }) {
    const site = new Function("o", "k", "misses", "currentTier", "report", `
        const count = misses(); // ${++serial}
        const result = ${expression};
        report[0] = misses() - count;
        report[1] = currentTier();
        return result;`);
    noInline(site);
    if (tier < 3)
        (tier < 2 ? noDFG : noFTL)(site);
    const report = new Int32Array(2);
    const access = (o, k) => site(o, k, misses, $vm.currentTier, report);
    const isInTier = () => !hasJIT || report[1] >= tier;
    const expect = (object, expected, when) => {
        let result;
        try {
            result = access(object, key);
        } catch (error) {
            result = error.name;
        }
        assert(Object.is(result, expected), `${expression} with ${base}${crowd ? " in a crowd" : ""}: ${String(result)} ${when}, not ${String(expected)}`);
    };

    // Each tier has caches of its own.
    for (let i = 0, inTier = 0; crowd && i - inTier < 10 * testLoopCount && inTier < 600; ++i, inTier += isInTier())
        access(crowd[i % crowd.length](), key);
    // They keep their structures alive.
    const used = [];
    let hits = 0;
    for (let i = 0; i < 20000 && hits < 20; ++i) {
        used.push(base());
        expect(used[i], before, "at first");
        hits = isInTier() && (!report[0] || (i > 100 && !isCached)) ? hits + 1 : 0;
    }
    assert(hits === 20, `${expression} with ${base}${crowd ? " in a crowd" : ""} ${isInTier() ? "was not cached" : "stayed in tier " + report[1]}`);
    if (!change)
        return;
    const next = base();
    new Thread(change, next).join();
    expect(next, after, "after the change");
}

function crowdOf(prepare) {
    const kept = [];
    return Array.from({ length: 20 }, (_, i) => () => kept[i] = prepare({ ["own" + i]: i }));
}
