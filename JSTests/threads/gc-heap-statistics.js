//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

const before = memoryUsageStatistics();
const kept = inParallel(3, () => {
    const dates = [];
    for (let i = 0; i < 1000; ++i) {
        dates.push(new Date(i));
        if (!(i % 250))
            assert(memoryUsageStatistics().objectTypeCounts.Date >= dates.length);
    }
    return dates;
});
gc();

for (const statistics of [memoryUsageStatistics(), new Thread(memoryUsageStatistics).join()]) {
    assert(statistics.objectTypeCounts.Date >= 3000);
    assert(statistics.objectCount >= before.objectCount + 3000);
    shouldBe(statistics.globalObjectCount, before.globalObjectCount);
}
