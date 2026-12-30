//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", "--useConcurrentJIT=0", "--thresholdForJITAfterWarmUp=10", "--thresholdForJITSoon=10")
load("./resources/harness.js", "caller relative");

// With more copies of a class than the table holds, a site stops evicting, so some of its entries last until their next turn.
const make = () => class { constructor() { this.a = 1; } method() { } };
for (let i = 0; i < 200; ++i)
    new (make());
const classes = Array.from({ length: 6000 }, make), instances = classes.map(C => new C);
for (const access of [i => new classes[i], i => instances[i].method]) {
    noInline(access);
    let fewest = Infinity;
    for (let round = 0; round < 40 && fewest >= 0.9; ++round) {
        const before = $vm.missesOfInlineCaches();
        for (let i = 0; i < classes.length; ++i)
            access(i);
        fewest = Math.min(fewest, ($vm.missesOfInlineCaches() - before) / classes.length);
    }
    assert(fewest < 0.9, `${access} has ${fewest} misses for each class`);

    // It learns at the first miss again if each is used several times in a row.
    const before = $vm.missesOfInlineCaches();
    for (let i = 0; i < 4 * classes.length; ++i)
        access(i >> 2);
    const misses = ($vm.missesOfInlineCaches() - before) / classes.length;
    assert(misses < 1.3, `${access} has ${misses} misses for four uses of a class`);
}

// Also if the second use is at another site.
const twice = o => o.method && o.method;
noInline(twice);
instances.forEach(twice);
const before = $vm.missesOfInlineCaches();
instances.forEach(twice);
const misses = ($vm.missesOfInlineCaches() - before) / instances.length;
assert(misses < 1.3, `${misses} misses at two sites for each class`);
