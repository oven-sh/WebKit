//@ requireOptions("--useJSThreads=1", "--useConcurrentJIT=0", "--validateSharedAccesses=1")
//@ requireOptions("--thresholdForOptimizeAfterWarmUp=1000", "--thresholdForOptimizeAfterLongWarmUp=1000", "--thresholdForOptimizeSoon=1000") # The caches have to fill first.
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// More pairs of a structure and a name than the megamorphic table has first places, with each kind of entry.
const fill = (object, count) => { for (let i = 0; i < count; ++i) object["filler" + i] = i; return object; };
const kinds = [
    i => [{ x: i }, i],
    i => [Object.assign(fill({ }, 20), { x: i }), i],
    i => [Object.create({ x: i }), i],
    i => [Object.create(Object.create(Object.assign(fill({ }, 20), { x: i }))), i],
    () => [{ }, undefined],
    () => [Object.create(null), undefined],
];
const cases = Array.from({ length: 1200 }, (_, i) => {
    const pair = kinds[i % kinds.length](i);
    pair[0]["name" + i] = 0;
    return pair;
});
// The table cannot answer for these.
const others = [[{ get x() { return 1; } }, 1], [Object.create({ get x() { return 2; } }), 2], [new Proxy({ x: 3 }, { }), 3], ["text", undefined], [5, undefined], [Symbol(), undefined]];

// With three structures, the site is generic because it has exited.
new Thread(() => {
    for (const count of [3, cases.length]) {
        const read = new Function("o", "a", "b", `const sum = a + b, value = o.x; return [currentTier(), value, sum + a, o]; // ${count}`);
        noInline(read);
        const check = ([object, expected]) => {
            const [tier, value, sum, same] = read(object, 1, 2);
            assert(value === expected && sum === 4 && same === object, `${value} for ${expected}`);
            return tier;
        };
        shouldReachTier("one structure", () => check(cases[0]));
        let calls = 0;
        while (calls < 5000)
            check(cases[calls++ % count]);
        shouldReachTier("several structures", () => check(cases[calls++ % count]));
        for (let i = 0; i < 4; ++i)
            [...cases, ...others].forEach(check);
    }
}).join();
