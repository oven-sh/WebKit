//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--useDollarVM=1", "--useConcurrentJIT=0", "--thresholdForJITAfterWarmUp=10", "--thresholdForJITSoon=10")
load("./resources/harness.js", "caller relative");

// Hot keys get their entries at once, also if the megamorphic table is full of cold ones.
const keys = [..."abcdefghijklmnopqrst"], repeats = 20;
const objects = Array.from({ length: 400 }, (_, i) => Object.fromEntries(["own" + i, ...keys].map(key => [key, 1])));
for (const access of [(o, key) => o[key], (o, key) => o[key] = 1]) {
    noInline(access);
    const before = $vm.missesOfInlineCaches();
    for (const o of objects) {
        for (let i = 0; i < repeats * keys.length; ++i)
            access(o, keys[i % keys.length]);
    }
    const missesPerKey = ($vm.missesOfInlineCaches() - before) / objects.length / keys.length;
    assert(missesPerKey < 4, `${access} has ${missesPerKey} misses for each key`);
}
