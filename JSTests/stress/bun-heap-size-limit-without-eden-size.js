//@ runDefault("--useConcurrentGC=0")
function collections(maxEdenSize) {
    fullGC();
    $vm.setHeapSizeLimit(1024 * 1024 * 1024, maxEdenSize);
    const times = new Set;
    for (let i = 0; i < 1e5; ++i) {
        globalThis.garbage = { i };
        if (!(i % 100))
            times.add($vm.totalGCTime());
    }
    return times.size;
}

const far = collections(1024 * 1024 * 1024);
const none = collections(0);
if (none > far + 2)
    throw new Error(`${none} collections, where ${far} do`);
