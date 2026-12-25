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

// objectCount counts marks, so it is too low while a full collection is under way, which can be at any time with --collectContinuously.
function settledStatistics()
{
    for (const deadline = Date.now() + 30000; ;) {
        const statistics = memoryUsageStatistics();
        if (statistics.objectCount >= before.objectCount + 3000 || Date.now() > deadline)
            return statistics;
    }
}

for (const statistics of [settledStatistics(), new Thread(settledStatistics).join()]) {
    assert(statistics.objectTypeCounts.Date >= 3000);
    assert(statistics.objectCount >= before.objectCount + 3000);
    shouldBe(statistics.globalObjectCount, before.globalObjectCount);
}
