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

// Names that are made in a row lie at regular distances, and so do structures. They still have to be spread over the table.
function shouldBeSpread(what, listsOfNames)
{
    let misses = 0, reads = 0;
    for (const names of listsOfNames) {
        const objects = Array.from({ length: 20 }, (_, i) => ({ ...Object.fromEntries([...names].map(name => [name, 1])), ["last" + i]: 1 }));
        const read = new Function("o", `return ${[...names].map(name => "o." + name).join(" + ")}`);
        noInline(read);
        for (let round = 0; round < 200; ++round) {
            const before = $vm.missesOfInlineCaches();
            objects.forEach(read);
            if (round >= 100) {
                misses += $vm.missesOfInlineCaches() - before;
                reads += objects.length * names.length;
            }
        }
    }
    assert(misses < reads / 5, `${misses} of ${reads} reads of ${what} missed`);
}
shouldBeSpread("letters", ["abcdefgh", "ijklmn", "opqrstuv"]);

// The allocator decides at which lengths the two distances fit each other. The first names fill its holes.
const allNames = Array.from({ length: 9 }, (_, size) => Object.fromEntries(Array.from({ length: 300 }, (_, i) => [String(i).padStart(8 + 16 * size, "n"), 1])));
shouldBeSpread("longer names", allNames.map(names => Object.keys(names).slice(-12)));
